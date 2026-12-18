/* Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2025 R2 Rationality OÜ (info at r2rationality dot com) */

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <queue>
#include <source_location>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <boost/container/flat_map.hpp>
#include <boost/thread.hpp>

#include "logger.hpp"
#include "memory.hpp"
#include "mutex.hpp"
#include "progress.hpp"
#include "scheduler.hpp"
#include "scope-exit.hpp"
#include "timer.hpp"

namespace fmt {
    template<>
    struct formatter<boost::thread::id>: formatter<int> {
        template<typename FormatContext>
        auto format(const auto &v, FormatContext &ctx) const -> decltype(ctx.out())
        {
            std::ostringstream ss {};
            ss << v;
            return fmt::format_to(ctx.out(), "{}", ss.str());
        }
    };
}

namespace turbo {
    struct scheduler::impl {
    private:
        struct task_stat {
            size_t submitted = 0;
            size_t queued = 0;
            size_t completed = 0;
            double cpu_time = 0.0;
        };
        using task_stats_map = std::unordered_map<std::string, task_stat>;

        struct wait_all_state {
            // Only progress readers access todo outside _tasks_mutex.
            std::atomic_size_t todo = 0;
            size_t errors = 0;
            task_stat *group = nullptr;
            std::optional<size_t> worker;
            bool sleeping = false;

            size_t remaining() const { return todo.load(std::memory_order_relaxed); }
            bool done() const { return !remaining() && !group->queued; }
        };
    public:
        explicit impl(const size_t user_num_workers):
            _num_workers{user_num_workers}
        {
            if (_num_workers == 0) [[unlikely]]
                throw error("the number of worker threads must be greater than zero!");
            logger::info("scheduler started, worker count: {}", _num_workers);
            _worker_tasks.resize(_num_workers);
            _worker_ids.reserve(_num_workers);
            // One worker is a special case handled by the process method itself
            if (_num_workers == 1) {
                _worker_ids.emplace(boost::this_thread::get_id(), 0);
            } else {
                boost::thread::attributes attrs {};
                attrs.set_stack_size(16 << 20);
                for (size_t i = 0; i < _num_workers; ++i) {
                    _workers.emplace_back(attrs, [this, i]() { _worker_thread(i); });
                    _worker_ids.emplace_hint(_worker_ids.end(), _workers.back().get_id(), i);
                }
            }
        }

        ~impl()
        {
            {
                mutex::scoped_lock lock { _tasks_mutex };
                _destroy = true;
            }
            _tasks_cv.notify_all();
            for (auto &w: _workers)
                w.join();
            _workers.clear();

            logger::debug("scheduler's peak RAM use: {} MB", memory::max_usage_mb());
            logger::debug("scheduler's cumulative cpu utilization statistics by task group:");
            task_stats_map grouped_stats {};
            double total_cpu_time = 0;
            for (const auto &[task_name, stats]: _task_stats) {
                const auto pos = task_name.find(':');
                auto [it, created] = grouped_stats.try_emplace(std::string { pos == task_name.npos ? task_name : task_name.substr(0, pos) }, stats);
                if (!created) {
                    it->second.submitted += stats.submitted;
                    it->second.completed += stats.completed;
                    it->second.cpu_time += stats.cpu_time;
                }
                total_cpu_time += stats.cpu_time;
            }
            std::vector<std::pair<std::string, task_stat>> sorted_stats {};
            std::copy(grouped_stats.begin(), grouped_stats.end(), std::back_inserter(sorted_stats));
            std::sort(sorted_stats.begin(), sorted_stats.end(), [](const auto &a, const auto &b) { return a.second.cpu_time > b.second.cpu_time; });
            for (const auto &[task_name, stats]: sorted_stats) {
                logger::debug("task: {} submitted: {} completed: {} cpu_time: {:0.3f} sec ({:0.1f}%)",
                    task_name, stats.submitted, stats.completed, stats.cpu_time, 100 * stats.cpu_time / total_cpu_time);
            }
            logger::debug("total cpu time spent by all tasks: {:0.3f} sec", total_cpu_time);
        }

        size_t num_workers() const
        {
            return _num_workers;
        }

        size_t cancel(const cancel_predicate_t &pred)
        {
            mutex::unique_lock tasks_lock { _tasks_mutex };
            const auto num_cancelled = _tasks.erase_if([&](const queued_task &task) {
                if (!pred(task.task_group, task.param))
                    return false;
                task.finish(true);
                return true;
            });
            _unlock_and_notify_waiter(tasks_lock);
            _finish_tasks(num_cancelled);
            return num_cancelled;
        }

        void post(scheduled_task task, const std::shared_ptr<wait_all_state> &wait={})
        {
            mutex::unique_lock tasks_lock { _tasks_mutex };
            auto &stats = _task_stats[task.task_group];
            _tasks.push({ std::move(task), &stats, wait });
            ++stats.submitted;
            ++stats.queued;
            if (wait)
                wait->todo.store(wait->remaining() + 1, std::memory_order_relaxed);
            {
                mutex::scoped_lock process_lock { _process_mutex };
                _num_outstanding.fetch_add(1, std::memory_order_relaxed);
            }
            tasks_lock.unlock();
            _tasks_cv.notify_one();
        }

        void on_error(const std::string &task_group, const error_observer_t &obs, const bool replace)
        {
            if (task_count(task_group) != 0) [[unlikely]]
                throw error{"observers for task '{}' must be configured before task submission!", task_group};
            const mutex::scoped_lock lock { _observers_mutex };
            auto [it, created] = _observers.emplace(task_group, obs);
            if (!created) {
                if (!replace) [[unlikely]]
                    throw error{"task {}: on_error observer has already been set!", task_group};
                it->second = obs;
            }
        }

        size_t task_count(const std::string &task_group)
        {
            size_t cnt = 0;
            {
                mutex::scoped_lock lock { _tasks_mutex };
                if (const auto it = _task_stats.find(task_group); it != _task_stats.end())
                    cnt = it->second.queued;
            }
            return cnt;
        }

        bool process_ok(const bool report_status=true, const std::source_location &loc=std::source_location::current())
        {
            timer t { fmt::format("scheduler::process_ok call from {}:{}", loc.file_name(), loc.line()), logger::level::debug, true };
            bool must_be_false = false;
            if (!_process_running.compare_exchange_strong(must_be_false, true)) [[unlikely]]
                throw error("nested calls to scheduler::process are prohibited!");
            const auto finalize = [&] {
                {
                    mutex::scoped_lock observers_lock { _observers_mutex };
                    _observers.clear();
                }
                _process_running = false;
                _success = true;
            };
            try {
                _process(report_status);
                const bool res = _success.load();
                finalize();
                return res;
            } catch (const std::exception &ex) {
                logger::warn("scheduler::process failed: {}", ex.what());
                finalize();
                throw;
            }
        }

        void process(const bool report_status=true, const std::source_location &loc=std::source_location::current())
        {
            if (!process_ok(report_status, loc)) [[unlikely]]
                throw error("some scheduled tasks have failed, please consult logs for more details");
        }

        void process_once(const bool report_status=true)
        {
            _process_once(report_status, _num_workers == 1 && !_process_running && _num_outstanding.load(std::memory_order_relaxed));
        }

        void wait_all_done(const std::string &task_group, const wait_all_submit_func_t &submit_func)
        {
            if (_num_workers < 4) [[unlikely]]
                throw error{"wait_all_done relies on a high worker count but got {} worker threads!", _num_workers};
            const auto start = std::chrono::steady_clock::now();
            auto next_report = start + default_update_interval;
            auto next_warn = start + std::chrono::seconds{10};
            const auto state = std::make_shared<wait_all_state>();
            const todo_count_t todo { state, &state->todo };
            state->worker = _get_worker_id();
            mutex::unique_lock lock { _tasks_mutex };
            if (_wait_all) [[unlikely]]
                throw error("concurrent wait_all_done calls are not allowed!");
            state->group = &_task_stats[task_group];
            if (state->group->queued) [[unlikely]]
                throw error{"wait_all task group '{}' is already in use!", task_group};
            _wait_all = state.get();
            const auto reset = make_scope_exit([&] {
                if (!lock.owns_lock())
                    lock.lock();
                _wait_all = nullptr;
            });
            lock.unlock();
            std::exception_ptr deferred_error;
            try {
                submit_func(todo, [&](auto task) { post(std::move(task), state); });
            } catch (...) {
                // Submitted work can still hold references to the caller's stack.
                deferred_error = std::current_exception();
            }
            lock.lock();
            while (!state->done()) {
                const auto now = std::chrono::steady_clock::now();
                const auto deadline = std::min(next_report, next_warn);
                if (now >= deadline) [[unlikely]] {
                    const auto remaining = state->remaining(), errors = state->errors;
                    lock.unlock();
                    try {
                        if (now >= next_warn) {
                            next_warn = now + std::chrono::seconds{10};
                            logger::warn("wait_all_done takes longer than expected task: {} todo: {} errors: {} waiting for: {} secs",
                                task_group, remaining, errors, std::chrono::duration_cast<std::chrono::seconds>(now - start).count());
                        }
                        if (now >= next_report) {
                            next_report = now + default_update_interval;
                            _report_status();
                        }
                    } catch (...) {
                        if (!deferred_error)
                            deferred_error = std::current_exception();
                    }
                } else if (_can_help()) {
                    _worker_execute(*state->worker, lock);
                } else {
                    state->sleeping = true;
                    _tasks_done_cv.wait_until(lock, deadline);
                    state->sleeping = false;
                    continue;
                }
                lock.lock();
            }
            if (deferred_error) [[unlikely]]
                std::rethrow_exception(deferred_error);
            if (state->errors) [[unlikely]]
                throw scheduler_error{"wait_all_done {} - there were failed tasks; cannot continue", task_group};
        }
    private:
        struct queued_task: scheduled_task {
            task_stat *stats;
            std::shared_ptr<wait_all_state> wait;

            void finish(bool failed) const
            {
                --stats->queued;
                if (wait) {
                    wait->errors += failed;
                    wait->todo.store(wait->remaining() - 1, std::memory_order_relaxed);
                }
            }
        };

        struct task_queue: std::priority_queue<queued_task> {
            queued_task take()
            {
                std::pop_heap(c.begin(), c.end(), comp);
                auto task = std::move(c.back());
                c.pop_back();
                return task;
            }

            size_t erase_if(const auto &pred)
            {
                const auto removed = std::erase_if(c, pred);
                if (removed)
                    std::make_heap(c.begin(), c.end(), comp);
                return removed;
            }
        };

        bool _can_help() const
        {
            return _wait_all->worker && !_tasks.empty() && _tasks.top().wait.get() == _wait_all;
        }

        void _unlock_and_notify_waiter(mutex::unique_lock &lock)
        {
            const bool wake = _wait_all && _wait_all->sleeping && (_wait_all->done() || _can_help());
            if (wake)
                _wait_all->sleeping = false;
            lock.unlock();
            if (wake)
                _tasks_done_cv.notify_one();
        }

        mutable mutex::unique_lock::mutex_type _tasks_mutex alignas(mutex::alignment) {};
        std::condition_variable _tasks_cv alignas(mutex::alignment) {};
        std::condition_variable _tasks_done_cv {};
        wait_all_state *_wait_all = nullptr;
        task_queue _tasks {};
        static constexpr std::string_view wait_task_name { "__WAIT_FOR_TASKS__" };
        task_stats_map _task_stats {};
        // Queued tasks and waiters rely on stable entries across rehashes. Never erase them.
        task_stat &_wait_stat = _task_stats.try_emplace(std::string { wait_task_name }).first->second;

        mutable mutex::unique_lock::mutex_type _process_mutex alignas(mutex::alignment) {};
        std::condition_variable _process_cv alignas(mutex::alignment) {};
        std::atomic_size_t _num_outstanding = 0;

        using observer_map = std::unordered_map<std::string, error_observer_t>;
        mutable mutex::unique_lock::mutex_type _observers_mutex alignas(mutex::alignment) {};
        observer_map _observers {};

        std::vector<boost::thread> _workers {};
        boost::container::flat_map<boost::thread::id, size_t> _worker_ids {};
        std::vector<std::optional<std::string>> _worker_tasks {};
        const size_t _num_workers;
        bool _destroy = false;
        std::atomic_bool _success { true };
        std::atomic_bool _process_running { false };
        std::atomic<std::chrono::time_point<std::chrono::system_clock>> _report_next_time { std::chrono::system_clock::now() + default_update_interval };

        std::optional<size_t> _get_worker_id() const
        {
            const auto w_it = _worker_ids.find(boost::this_thread::get_id());
            if (w_it != _worker_ids.end())
                return w_it->second;
            return {};
        }

        void _finish_tasks(const size_t num_tasks=1)
        {
            if (num_tasks == 0)
                return;
            bool all_done = false;
            {
                mutex::scoped_lock process_lock { _process_mutex };
                all_done = _num_outstanding.fetch_sub(num_tasks, std::memory_order_acq_rel) == num_tasks;
            }
            if (all_done)
                _process_cv.notify_all();
        }

        void _report_status()
        {
            const auto now = std::chrono::system_clock::now();
            auto prev_next_time = _report_next_time.load();
            if (now >= prev_next_time) {
                const auto next_next_time = now + default_update_interval;
                if (_report_next_time.compare_exchange_strong(prev_next_time, next_next_time)) {
                    const auto num_tasks = _num_outstanding.load(std::memory_order_relaxed);
                    std::map<std::string, size_t> active_tasks {};
                    {
                        mutex::scoped_lock tasks_lk { _tasks_mutex };
                        for (const auto &task_name: _worker_tasks) {
                            if (task_name)
                                ++active_tasks[*task_name];
                        }
                    }
                    logger::debug("scheduler tasks total: {} active: {} rss_mb: {} peak_rss_mb: {}",
                        num_tasks, active_tasks, memory::my_usage_mb(), memory::max_usage_mb());
                    progress::get().inform();
                }
            }
        }

        void _worker_execute(const size_t worker_idx, mutex::unique_lock &lock)
        {
            const auto start_time = std::chrono::system_clock::now();
            auto task = _tasks.take();
            auto &worker_task = _worker_tasks[worker_idx];
            auto prev_task = std::move(worker_task);
            worker_task = prev_task ? fmt::format("{}/{}", *prev_task, task.task_group) : task.task_group;
            _unlock_and_notify_waiter(lock);

            bool failed = false;
            std::optional<scheduled_task_error> task_err;
            try {
                task.task();
            } catch (const std::exception &ex) {
                failed = true;
                logger::warn("worker-{} task {} std::exception: {}", worker_idx, task.task_group, ex.what());
                if (!task.wait)
                    task_err.emplace(std::source_location::current(), std::move(task), "task: '{}' error: '{}' of type: '{}'!", task.task_group, ex.what(), typeid(ex).name());
            } catch (...) {
                failed = true;
                logger::warn("worker-{} task {} unknown exception", worker_idx, task.task_group);
                if (!task.wait)
                    task_err.emplace(std::source_location::current(), std::move(task), "task: '{}' unknown exception", task.task_group);
            }
            if (failed) [[unlikely]]
                _success = false;
            // Release captures before publishing completion to the barrier.
            task.task = {};
            task.param.reset();
            const auto cpu_time = std::chrono::duration<double> { std::chrono::system_clock::now() - start_time }.count();
            lock.lock();
            task.finish(failed);
            ++task.stats->completed;
            task.stats->cpu_time += cpu_time;
            worker_task = std::move(prev_task);
            _unlock_and_notify_waiter(lock);

            if (task_err) [[unlikely]] {
                std::scoped_lock o_lk { _observers_mutex };
                if (auto it = _observers.find(task_err->task().task_group); it != _observers.end()) {
                    logger::run_log_errors([&] {
                        it->second(*task_err);
                    });
                }
            }
            _finish_tasks();
        }

        bool _worker_try_execute(size_t worker_idx, const std::optional<std::chrono::milliseconds> wait_interval_ms)
        {
            const auto sleep_start_time = std::chrono::system_clock::now();
            mutex::unique_lock lock { _tasks_mutex };
            _tasks_cv.wait_for(lock, *wait_interval_ms, [&] {
                return !_tasks.empty() || _destroy;
            });
            _wait_stat.cpu_time += std::chrono::duration<double> { std::chrono::system_clock::now() - sleep_start_time }.count();
            if (_destroy) [[unlikely]]
                return false;
            if (!_tasks.empty())
                _worker_execute(worker_idx, lock);
            return true;
        }

        void _worker_thread(size_t worker_idx)
        {
            static auto wait_ms = default_wait_interval;
            while (_worker_try_execute(worker_idx, wait_ms)) {
            }
        }

        void _process_once(const bool report_status, const bool process_tasks)
        {
            // In the single-worker mode, the tasks are executed in the loop
            if (process_tasks) {
                if (const auto w_id = _get_worker_id(); w_id)
                    _worker_try_execute(*w_id, default_wait_interval);
                else
                    logger::warn("Thread {} outside of the worker pool attempted to execute tasks", boost::this_thread::get_id());
            }
            if (report_status)
                _report_status();
        }

        void _process(const bool report_status)
        {
            if (_num_workers == 1) {
                while (_num_outstanding.load(std::memory_order_acquire) != 0)
                    _process_once(report_status, true);
            } else {
                mutex::unique_lock process_lock { _process_mutex };
                while (_num_outstanding.load(std::memory_order_acquire) != 0) {
                    _process_cv.wait_for(process_lock, default_update_interval, [&] {
                        return _num_outstanding.load(std::memory_order_acquire) == 0;
                    });
                    process_lock.unlock();
                    if (report_status)
                        _report_status();
                    process_lock.lock();
                }
            }
            if (report_status)
                progress::get().inform();
        }
    };

    size_t scheduler::default_worker_count()
    {
        if (const auto *env_workers_str = std::getenv("TURBO_WORKERS"); env_workers_str != nullptr) {
            const auto env_workers = std::stoul(env_workers_str);
            if (env_workers != 0) {
                return env_workers;
            }
        }
        return std::max(1U, std::thread::hardware_concurrency());
    }

    scheduler::scheduler(size_t user_num_workers)
        : _impl { std::make_unique<impl>(user_num_workers) }
    {
    }

    scheduler::~scheduler() =default;

    size_t scheduler::num_workers() const
    {
        return _impl->num_workers();
    }

    size_t scheduler::cancel(const cancel_predicate_t &pred)
    {
        return _impl->cancel(pred);
    }

    void scheduler::submit(std::string name, int64_t priority, task_func_t task, std::optional<std::any> param)
    {
        _impl->post({ priority, std::move(name), std::move(task), std::move(param) });
    }

    void scheduler::on_error(const std::string &task_group, const error_observer_t &obs, const bool replace)
    {
        _impl->on_error(task_group, obs, replace);
    }

    bool scheduler::process_ok(bool report_status, const std::source_location &loc)
    {
        return _impl->process_ok(report_status, loc);
    }

    void scheduler::process(bool report_status, const std::source_location &loc)
    {
        _impl->process(report_status, loc);
    }

    void scheduler::process_once(const bool report_status)
    {
        _impl->process_once(report_status);
    }

    void scheduler::wait_all(const std::string &task_group, const wait_all_submit_func_t &submit_func)
    {
        return _impl->wait_all_done(task_group, submit_func);
    }
}
