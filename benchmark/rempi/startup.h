#ifndef BENCHMARK_REMPI_STARTUP_H
#define BENCHMARK_REMPI_STARTUP_H

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

static inline void benchmark_rempi_thread(const char *symbol)
{
    void (*change_tracing)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, symbol);
    if (change_tracing) {
        change_tracing();
    } else if (getenv("REMPI_CR_RESTART") && getenv("REMPI_CR_RESTART")[0] == '1') {
        fprintf(stderr, "The installed ReMPI library does not export %s\n", symbol);
        abort();
    }
}

static inline void benchmark_rempi_startup(void)
{
    benchmark_rempi_thread("rempi_cr_exclude_thread");
}

static inline void benchmark_rempi_start_iterations(void)
{
    benchmark_rempi_thread("rempi_cr_include_thread");
}

#endif
