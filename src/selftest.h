#ifndef VM_SELFTEST_H
#define VM_SELFTEST_H

#include "vm.h"

typedef struct {
    const char *name;
    VmExecutionEngine engine;
    bool engine_selected;
    bool list;
} VmSelftestOptions;

int run_selftests(const VmSelftestOptions *options);
int run_benchmark(void);

#endif // VM_SELFTEST_H
