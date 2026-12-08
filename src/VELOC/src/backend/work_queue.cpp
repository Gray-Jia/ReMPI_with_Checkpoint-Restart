#include "work_queue.hpp"
#include "common/command.hpp"
#include "modules/module_manager.hpp"

#include <dlfcn.h>
#include <queue>
#include <future>
#include <sched.h>
#include <condition_variable>
#include <mutex>
#include <thread>

static void exclude_backend_thread_from_rempi()
{
    using exclude_thread = void (*)();
    static const auto exclude = reinterpret_cast<exclude_thread>(
        dlsym(RTLD_DEFAULT, "rempi_cr_exclude_thread"));
    if (exclude) exclude();
}

void start_main_loop(const config_t &cfg, MPI_Comm comm) {
    std::condition_variable thread_cond;
    std::mutex thread_lock;
    bool init_finished = false;
    std::thread([&]() {
        exclude_backend_thread_from_rempi();
        unsigned int max_parallelism;
        if (!cfg.get_optional("max_parallelism", max_parallelism))
            max_parallelism = std::thread::hardware_concurrency();

        cpu_set_t cpu_mask;
        CPU_ZERO(&cpu_mask);
        long nproc = sysconf(_SC_NPROCESSORS_ONLN);
        for (int i = 0; i < nproc; i++)
            CPU_SET(i, &cpu_mask);
	sched_setaffinity(0, sizeof(cpu_set_t), &cpu_mask);

        backend_cleanup();
        comm_backend_t<command_t> command_queue;
        module_manager_t modules;
        modules.add_default(cfg, comm);
        {
            std::lock_guard<std::mutex> lock(thread_lock);
            init_finished = true;
            thread_cond.notify_one();
        }

        std::queue<std::future<void> > work_queue;
        command_t c;
        while (true) {
            auto f = command_queue.dequeue_any(c);
            work_queue.push(std::async(std::launch::async, [=, &modules] {
                exclude_backend_thread_from_rempi();
                // lower worker thread priority and set its affinity to whole CPUSET
                sched_setaffinity(0, sizeof(cpu_set_t), &cpu_mask);
                nice(10);
                f(modules.notify_command(c));
            }));
            if (work_queue.size() >= (unsigned int)max_parallelism) {
                work_queue.front().wait();
                work_queue.pop();
            }
        }
    }).detach();
    std::unique_lock<std::mutex> lock(thread_lock);
    thread_cond.wait(lock, [&] { return init_finished; });
}
