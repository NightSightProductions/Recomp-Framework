// host/process.h on macOS: dyld's executable path, Mach's thread, host and VM queries, and posix_spawn for commands.
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#include <mach/mach_vm.h>
#endif
#include "host/process.h"
#if !TARGET_OS_IPHONE
#include <errno.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif

int host_executable_path(char *path, uint32_t size) {
    return _NSGetExecutablePath(path, &size) == 0;
}

static uint64_t time_value_ns(time_value_t time) {
    return (uint64_t)time.seconds * 1000000000ull + (uint64_t)time.microseconds * 1000ull;
}

int host_thread_cpu_time(uint64_t *user_ns, uint64_t *kernel_ns) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    mach_port_t self = mach_thread_self();
    kern_return_t result = thread_info(self, THREAD_BASIC_INFO, (thread_info_t)&info, &count);
    mach_port_deallocate(mach_task_self(), self);
    if (result != KERN_SUCCESS)
        return 0;
    *user_ns = time_value_ns(info.user_time);
    *kernel_ns = time_value_ns(info.system_time);
    return 1;
}

int host_thread_cpu_time_of(pthread_t thread, uint64_t *user_ns, uint64_t *kernel_ns) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    mach_port_t port = pthread_mach_thread_np(thread);   // the thread's own port: not ours to deallocate
    if (port == MACH_PORT_NULL)
        return 0;
    if (thread_info(port, THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS)
        return 0;
    *user_ns = time_value_ns(info.user_time);
    *kernel_ns = time_value_ns(info.system_time);
    return 1;
}

int host_core_ticks(uint64_t *busy, uint64_t *total, int max) {
    natural_t cores = 0;
    processor_info_array_t info;
    mach_msg_type_number_t count;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &cores, &info, &count) != KERN_SUCCESS)
        return 0;
    int filled = (int)cores < max ? (int)cores : max;
    for (int k = 0; k < filled; k++) {
        // the counters are 32-bit
        const integer_t *ticks = info + CPU_STATE_MAX * k;
        busy[k] = (uint32_t)ticks[CPU_STATE_USER] + (uint32_t)ticks[CPU_STATE_SYSTEM] + (uint32_t)ticks[CPU_STATE_NICE];
        total[k] = busy[k] + (uint32_t)ticks[CPU_STATE_IDLE];
    }
    vm_deallocate(mach_task_self(), (vm_address_t)info, count * sizeof(integer_t));
    return filled;
}

int host_next_mapping(uint64_t *address, uint64_t *size, int *protection) {
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object;
#if TARGET_OS_IPHONE
    // iOS (which shares this file) has no mach_vm calls: vm_region_64 is the same query with the process's own
    // address type, which is 64 bits wide there
    vm_address_t start = (vm_address_t)*address;
    vm_size_t length;
    if (vm_region_64(mach_task_self(), &start, &length, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count,
                     &object) != KERN_SUCCESS)
        return 0;
#else
    mach_vm_address_t start = *address;
    mach_vm_size_t length;
    if (mach_vm_region(mach_task_self(), &start, &length, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count,
                       &object) != KERN_SUCCESS)
        return 0;
#endif
    *address = start;
    *size = length;
    *protection = info.protection;   // VM_PROT_READ/WRITE/EXECUTE are PROT_READ/WRITE/EXEC's values
    return 1;
}

int host_run_shell(const char *command) {
#if TARGET_OS_IPHONE
    (void)command;
    return -1;   // an iOS app can't start other programs
#else
    char *arguments[] = { "sh", "-c", (char *)command, NULL };
    pid_t child;
    if (posix_spawn(&child, "/bin/sh", NULL, NULL, arguments, environ) != 0)
        return -1;
    int status;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}
