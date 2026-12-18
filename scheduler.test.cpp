/* Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2025 R2 Rationality OÜ (info at r2rationality dot com) */

#include <array>
#include <cstdlib>
#include <future>
#include <latch>
#include <stdexcept>
#include <thread>
#include <turbo/common/test.hpp>
#include "scheduler.hpp"
#include "scope-exit.hpp"

using namespace std::literals;
using namespace turbo;

suite turbo_common_scheduler_suite = [] {
    "turbo::common::scheduler"_test = [] {
        "explicit worker counts take precedence over the environment"_test = [] {
            const auto set_workers = [](const char *value) {
#if defined(_WIN32)
                const auto result = _putenv_s("TURBO_WORKERS", value ? value : "");
#else
                const auto result = value ? setenv("TURBO_WORKERS", value, 1) : unsetenv("TURBO_WORKERS");
#endif
                if (result != 0) [[unlikely]] {
                    throw error("cannot set TURBO_WORKERS");
                }
            };
            const auto *current = std::getenv("TURBO_WORKERS");
            const auto previous = current ? std::optional<std::string> { current } : std::nullopt;
            const auto restore = make_scope_exit([&] { set_workers(previous ? previous->c_str() : nullptr); });
            set_workers("2");
            expect_equal(scheduler {}.num_workers(), size_t { 2 });
            expect_equal(scheduler { 1 }.num_workers(), size_t { 1 });
            expect(throws([] { scheduler sched { 0 }; }));
            set_workers("invalid");
            expect_equal(scheduler { 1 }.num_workers(), size_t { 1 });
        };
        /*"chained_scheduling"_test = [] {
            scheduler s {};
            size_t preproc_calls = 0;
            std::vector<std::string> preproc_done {};

            size_t merge_1_calls = 0;
            std::vector<std::string> merge_1_done;

            size_t merge_2_calls = 0;
            std::vector<std::string> merge_2_done;

            // processed in the manager thread, no locking is needed
            std::vector<std::string> preproc_ready, merge_1_ready;

            s.on_result("pre_process", [&](const std::any &res) {
                std::string path = std::any_cast<std::string>(res);
                ++preproc_calls;
                preproc_done.emplace_back(path);
                if (s.task_count("pre_process") == 0) {
                    std::vector<std::string> preproc_ready { preproc_done.begin(), preproc_done.end() };
                    while (preproc_ready.size() > 0) {
                        std::vector<std::string> merge_paths {};
                        while (preproc_ready.size() > 0 && merge_paths.size() < 4) {
                            merge_paths.push_back(preproc_ready.back());
                            preproc_ready.pop_back();
                        }
                        s.submit("merge_1/addr_use", 10, [merge_paths]() {
                            std::this_thread::sleep_for(std::chrono::milliseconds { 200 });
                            return merge_paths;
                        });
                    }
                }
            });
            s.on_result("merge_2/addr_use", [&](const std::any &res) {
                auto paths = std::any_cast<std::vector<std::string>>(res);
                ++merge_2_calls;
                for (const auto &p: paths) merge_2_done.emplace_back(p);
            });
            s.on_result("merge_1/addr_use", [&](const std::any &res) {
                auto paths = std::any_cast<std::vector<std::string>>(res);
                ++merge_1_calls;
                for (const auto &p: paths)
                    merge_1_done.emplace_back(p);
                merge_1_ready.insert(merge_1_ready.end(), paths.begin(), paths.end());
                if (s.task_count("merge_1/addr_use") == 0) {
                    s.submit("merge_2/addr_use", 1, [merge_1_ready] {
                        std::this_thread::sleep_for(400ms);
                        return merge_1_ready;
                    });
                    merge_1_ready.clear();
                }
            });
            for (size_t i = 0; i < 16; ++i) {
                std::string path = fmt::format("chunk-{}.in", i);
                s.submit("pre_process", 100, [path] {
                    std::this_thread::sleep_for(100ms);
                    return path;
                });
            }
            s.process();
            expect(preproc_calls == 16_u);
            expect(preproc_done.size() == 16_u);
            expect(merge_1_calls == 4_u);
            expect(merge_1_done.size() == 16_u);
            expect(merge_2_calls == 1_u);
            expect(merge_2_done.size() == 16_u);
            expect(s.num_workers() == scheduler::default_worker_count());
        };*/
        "exceptions"_test = [] {
            scheduler s {};
            size_t num_err = 0;
            s.on_error("bad_actor", [&](const auto &) {
                ++num_err;
            });
            s.submit("bad_actor", 100, [] { throw error("Ha ha! I told ya!"); });
            expect(!s.process_ok());
            expect_equal(1ULL, num_err);
        };
        "exceptions_no_observer"_test = [] {
            scheduler s {};
            s.submit("bad_actor", 100, []() { throw error("Ha ha! I told ya!"); });
            expect(throws([&]{ s.process(); }));
        };
        /*"observers are cleared after each process call"_test = [] {
            scheduler s {};
            size_t ok_cnt = 0;
            s.on_result("ok", [&](const auto &) {
                ok_cnt++;
            });
            s.submit("ok", 100, []() { return true; });
            s.process();
            expect(ok_cnt == 1);
            s.on_result("ok", [&](const auto &) {
                ok_cnt++;
            });
            s.submit("ok", 100, []() { return true; });
            s.process();
            expect(ok_cnt == 2); // increment only by 1 despite two on_result observer is registered two times
        };*/
        "resource management"_test = [] {
            struct resource {
                resource(): _ptr { std::make_shared<int>(22) } {
                    //std::cerr << fmt::format("resource created use_cout: {}\n", _ptr.use_count());
                }
                resource(const resource &v): _ptr { v._ptr } {
                    //std::cerr << fmt::format("resource copied use_cout: {}\n", _ptr.use_count());
                }
                ~resource() {
                    //std::cerr << fmt::format("resource destroyed use_cout: {}\n", _ptr.use_count());
                }
                long use_count() const {
                    return _ptr.use_count();
                }
            private:
                std::shared_ptr<int> _ptr {};
            };

            resource r {};
            expect_equal(1, r.use_count());
            scheduler s { 2 };
            /*s.on_result("test", [r](const auto &) {
                expect(r.use_count() == 2_l);
            });*/
            {
                auto task = [r] { return true; };
                expect_equal(2, r.use_count());
                s.submit("test", 100, std::move(task));
                s.process(false);
            }
            expect_equal(1, r.use_count());
        };
        "single worker polling advances queued work"_test = [] {
            scheduler sched{ 1 };
            size_t finished = 0;
            for (size_t i = 0; i < 2; ++i)
                sched.submit("poll", 1, [&] { ++finished; });
            sched.process_once(false);
            expect_equal(finished, 1U);
            sched.process(false);
            expect_equal(finished, 2U);
        };
        "empty task list works"_test = [] {
            {
                scheduler s {};
                s.process();
                // must not hang!
                expect(true);
            }
            {
                scheduler s { 1 };
                s.process();
                // must not hang!
                expect(true);
            }
        };
        "wait_for_count"_test = [] {
            scheduler s { 4 };
            std::latch started { 2 };
            std::array<size_t, 2> completed {};
            s.submit("test", 100, [&] {
                s.wait_all("wait", [&](const auto &, const auto &submit_f) {
                    submit_f({ 200, "wait", [&] {
                        started.arrive_and_wait();
                        completed[0] = 1;
                    }});
                    submit_f({ 300, "wait", [&] {
                        started.arrive_and_wait();
                        completed[1] = 1;
                    }});
                });
                // wait_all is the synchronization barrier for these non-atomic writes.
                expect_equal(1ULL, completed[0]);
                expect_equal(1ULL, completed[1]);
            });
            s.process();
        };
        "wait_all worker helps its own barrier"_test = [] {
            scheduler s { 4 };
            std::atomic_size_t helped_by_waiter = 0;
            s.submit("outer", 100, [&] {
                const auto waiter_id = std::this_thread::get_id();
                s.wait_all("wait", [&](const auto &, const auto &submit_f) {
                    for (size_t i = 0; i < 64; ++i) {
                        submit_f({ 200, "wait", [&, waiter_id] {
                            if (std::this_thread::get_id() == waiter_id)
                                helped_by_waiter.fetch_add(1, std::memory_order_relaxed);
                            std::this_thread::sleep_for(1ms);
                        }});
                    }
                });
            });
            s.process(false);
            expect(helped_by_waiter.load(std::memory_order_relaxed) > 0);
        };
        "wait_all wakes its worker when a higher priority task is removed"_test = [] {
            for (const bool cancel: { false, true }) {
                scheduler s { 4 };
                std::latch busy{ 3 }, release_one{ 1 }, release_rest{ 1 }, submitted{ 1 };
                for (size_t i = 0; i < 3; ++i)
                    s.submit("busy", 1, [&, i] {
                        busy.count_down();
                        (i ? release_rest : release_one).wait();
                    });
                busy.wait();
                std::promise<bool> helped;
                auto result = helped.get_future();
                s.submit("outer", 100, [&] {
                    const auto id = std::this_thread::get_id();
                    s.wait_all("wait", [&](const auto &, const auto &submit) {
                        s.submit("wait", 300, [&] { release_rest.wait(); }, std::any{ true });
                        submit({ 200, "wait", [&, id] { helped.set_value(id == std::this_thread::get_id()); } });
                        submitted.count_down();
                    });
                });
                submitted.wait();
                expect(result.wait_for(50ms) == std::future_status::timeout);
                if (cancel)
                    expect_equal(s.cancel([](const auto &, const auto &param) { return param.has_value(); }), 1U);
                else
                    release_one.count_down();
                const auto status = result.wait_for(2s);
                if (cancel)
                    release_one.count_down();
                release_rest.count_down();
                s.process(false);
                expect(status == std::future_status::ready && result.get());
            }
        };
        "wait_all drains task captures before reusing a group"_test = [] {
            scheduler s { 4 };
            std::promise<void> submitted, destroying, release;
            const auto submitted_f = submitted.get_future().share();
            auto destroying_f = destroying.get_future();
            const auto release_f = release.get_future().share();
            size_t completed = 0;
            auto waiter = std::async(std::launch::async, [&] {
                s.wait_all("reuse", [&](const auto &, const auto &submit_f) {
                    submit_f({ 200, "reuse", [&, submitted_f,
                        resource=std::shared_ptr<int>(new int {}, [&](int *p) {
                            destroying.set_value();
                            release_f.wait();
                            delete p;
                        })] {
                        // Ensure the submitting thread has dropped its task copy;
                        // the worker must own the final reference to the capture.
                        static_cast<void>(resource);
                        submitted_f.wait();
                        completed = 1;
                    }});
                    submitted.set_value();
                });
                s.wait_all("reuse", [&](const auto &, const auto &submit_f) {
                    submit_f({ 200, "reuse", [&] { completed = 2; } });
                });
            });
            expect(destroying_f.wait_for(5s) == std::future_status::ready);
            // The task body has returned, but its destruction and scheduler
            // bookkeeping are still pending. The barrier must not return yet.
            expect(waiter.wait_for(50ms) == std::future_status::timeout);
            release.set_value();
            expect(waiter.wait_for(2s) == std::future_status::ready);
            expect(nothrow([&] { waiter.get(); }));
            s.process(false);
            expect_equal(2ULL, completed);
        };
        "cancelling the last queued wait_all tasks releases the barrier without a worker"_test = [] {
            scheduler s { 4 };
            std::latch busy{ 4 }, release{ 1 };
            for (size_t i = 0; i < 4; ++i)
                s.submit("busy", 1, [&] { busy.count_down(); release.wait(); });
            busy.wait();
            std::promise<void> submitted;
            auto ready = submitted.get_future();
            scheduler::todo_count_t remaining;
            auto waiter = std::async(std::launch::async, [&] {
                s.wait_all("cancelled", [&](const auto &todo, const auto &submit) {
                    remaining = todo;
                    for (size_t i = 0; i < 8; ++i)
                        submit({ 1, "cancelled", [] {} });
                    s.submit("cancelled", 1, [] {});
                    submitted.set_value();
                });
            });
            ready.wait();
            const auto select = [](const auto &name, const auto &) { return name == "cancelled"; };
            const auto removed = s.cancel(select);
            const auto repeated = s.cancel(select);
            const auto status = waiter.wait_for(2s);
            release.count_down();
            expect_equal(removed, 9U);
            expect_equal(repeated, 0U);
            expect(status == std::future_status::ready);
            expect(throws<scheduler_error>([&] { waiter.get(); }));
            expect_equal(remaining->load(), 0U);
            s.wait_all("cancelled", [](const auto &, const auto &submit) {
                submit({ 1, "cancelled", [] {} });
            });
            expect(s.process_ok(false));
        };
        "wait_all drains accepted tasks before propagating a submission failure"_test = [] {
            scheduler s { 4 };
            std::atomic_size_t completed = 0;
            expect(throws<std::logic_error>([&] {
                s.wait_all("partial", [&](const auto &, const auto &submit) {
                    for (size_t i = 0; i < 16; ++i)
                        submit({ 1, "partial", [&] { ++completed; } });
                    throw std::logic_error{ "submission failed" };
                });
            }));
            expect_equal(completed.load(), 16U);
            expect(s.process_ok(false));
        };
        "wait_all cooperative task error releases barrier"_test = [] {
            scheduler s { 4 };
            std::atomic_bool barrier_error = false;
            scheduler::todo_count_t remaining;
            s.submit("outer", 100, [&] {
                try {
                    s.wait_all("wait", [&](const auto &todo, const auto &submit_f) {
                        remaining = todo;
                        submit_f({ 200, "wait", [] { throw error("expected test error"); }});
                    });
                } catch (const scheduler_error &) {
                    barrier_error.store(true, std::memory_order_relaxed);
                }
            });
            expect(!s.process_ok(false));
            expect(barrier_error.load(std::memory_order_relaxed));
            expect_equal(remaining->load(), 0U);
        };
        "wait_all leaves the group error observer intact"_test = [] {
            scheduler s { 4 };
            size_t observed = 0;
            s.on_error("wait", [&](const auto &) { ++observed; });
            s.submit("outer", 100, [&] {
                s.wait_all("wait", [&](const auto &, const auto &submit_f) {
                    submit_f({ 200, "wait", [] {} });
                });
                s.submit("wait", 100, [] { throw error("expected test error"); });
            });
            expect(!s.process_ok(false));
            expect_equal(observed, 1U);
        };
        /*"clear_observers"_test = [] {
            scheduler s {};
            std::optional<size_t> num_before {};
            std::optional<size_t> num_after {};
            s.submit_void("wait", 100, [&] {
                s.wait_all_done("ok", 2, [&] {
                    s.submit_void("ok", 100, []() {});
                    s.submit_void("ok", 100, []() {});
                });
                num_before = s.num_observers("ok");
                s.clear_observers("ok");
                num_after = s.num_observers("ok");
            });
            s.process();
            expect(num_before && num_before == 1);
            expect(num_after && num_after == 0);
        };*/
        /*"on_completion"_test = [] {
            scheduler s {};
            size_t num_completions = 0;
            "process clears completion handlers"_test = [&] {
                s.on_completion("wait", 2, [&] {
                    ++num_completions;
                });
                s.submit_void("wait", 200, [] {
                    std::this_thread::sleep_for(std::chrono::milliseconds { 500 });
                });
                expect(num_completions == 0_ull);
                s.process();
                expect(num_completions == 0_ull);
                s.submit_void("wait", 300, [] {
                    std::this_thread::sleep_for(std::chrono::milliseconds { 200 });
                });
                s.process();
                expect(num_completions == 0_ull);
            };
            "success"_test = [&] {
                s.on_completion("wait", 2, [&] {
                    ++num_completions;
                });
                s.submit_void("wait", 200, [] {
                    std::this_thread::sleep_for(std::chrono::milliseconds { 500 });
                });
                expect(num_completions == 0_ull);
                s.submit_void("wait", 300, [] {
                    std::this_thread::sleep_for(std::chrono::milliseconds { 200 });
                });
                s.process();
                expect(num_completions == 1_ull);
            };
        };*/
        "cancel"_test = [] {
            static constexpr size_t workers = 4;
            static constexpr size_t queued = 1000;
            scheduler s { workers };
            std::latch ready { workers + 1 };
            std::atomic_size_t num_cancelled = 0;
            std::atomic_size_t num_completed = 0;
            for (size_t i = 0; i < workers; ++i) {
                s.submit("task1", 200, [&] {
                    ready.arrive_and_wait();
                    const auto count = s.cancel([](const auto &name, const auto &param) {
                        return name == "task1" && param && std::any_cast<bool>(*param);
                    });
                    num_cancelled.fetch_add(count, std::memory_order_relaxed);
                }, true);
            }
            for (size_t i = 0; i < queued; ++i) {
                s.submit("task1", 100, [] {}, true);
                s.submit("task1", 10, [&] {
                    num_completed.fetch_add(1, std::memory_order_relaxed);
                }, false);
            }
            ready.arrive_and_wait();
            s.process();
            expect_equal(num_cancelled.load(), queued);
            expect_equal(num_completed.load(), queued);
        };
    };
};;
