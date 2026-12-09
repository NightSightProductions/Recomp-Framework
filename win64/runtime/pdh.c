// pdh.dll (performance counters): "\Processor(N)\% Processor Time" and "\Processor(_Total)\..." from the
// host's per-core CPU ticks (host_core_ticks). Other counters read 0.
// The game must see these succeed: its cleanup path for a missing pdh.dll frees an operator-new object
// through the engine allocator, which aborts with "Memory corruption before block" (never hit on Windows).
#include "rt.h"
#include "host/process.h"
#include <pthread.h>
#include <strings.h>

#define MAXCORES 64
#define TOTAL_LOAD MAXCORES   // load[] index of the average over all cores
typedef struct {
    uint64_t busy[MAXCORES];   // the ticks at the last sample
    uint64_t total[MAXCORES];
    double load[MAXCORES + 1];   // percent busy between the last two samples
    int have;
    int ncores;
} Query;
// a counter's core, or one of these
#define CORE_TOTAL -1   // _Total
#define CORE_UNSUPPORTED -2   // reads 0
typedef struct {
    Query *query;
    int core;
} Counter;
static pthread_mutex_t query_mutex = PTHREAD_MUTEX_INITIALIZER;

// PDH_FMT_COUNTERVALUE: CStatus, padding, then the value union
#define COUNTER_VALUE_STATUS 0
#define COUNTER_VALUE_VALUE 8
#define PDH_FMT_DOUBLE 0x200
#define PDH_FMT_LARGE 0x400

// PdhOpenQueryW(dataSource, userData, *hQuery)
void I_pdh_dll_PdhOpenQueryW(CPU *c) {
    wr64(A2, G(calloc(1, sizeof(Query))));
    RET(0);
}
void I_pdh_dll_PdhOpenQueryA(CPU *c) {
    I_pdh_dll_PdhOpenQueryW(c);
}
void I_pdh_dll_PdhCloseQuery(CPU *c) {   // counters may still point at it; leaked deliberately
    RET(0);
}
// PdhAddCounterW(hQuery, path, userData, *hCounter)
static void add_counter(CPU *c, int wide) {
    char *path = A1 ? (wide ? w16_to_utf8(PTR(A1)) : strdup(PTR(A1))) : strdup("");
    Counter *counter = calloc(1, sizeof *counter);
    counter->query = PTR(A0);
    counter->core = CORE_UNSUPPORTED;
    const char *object = strcasestr(path, "\\Processor(");
    const char *processor_time = strcasestr(path, "% Processor Time");
    if (!object)
        object = strcasestr(path, "\\Processor Information(");
    if (object && processor_time) {
        // the instance: "_Total", "N", or "group,N" for Processor Information
        const char *instance = strchr(object, '(') + 1;
        if (!strncasecmp(instance, "_Total", 6))
            counter->core = CORE_TOTAL;
        else {
            const char *comma = strchr(instance, ',');
            int core = atoi(comma && comma < strchr(instance, ')') ? comma + 1 : instance);
            counter->core = core >= 0 && core < MAXCORES ? core : CORE_UNSUPPORTED;
        }
    }
    if (counter->core == CORE_UNSUPPORTED)
        rt_log("[pdh] counter %s not supported (reads 0)\n", path);
    free(path);
    wr64(A3, G(counter));
    RET(0);
}
void I_pdh_dll_PdhAddCounterW(CPU *c) {
    add_counter(c, 1);
}
void I_pdh_dll_PdhAddCounterA(CPU *c) {
    add_counter(c, 0);
}
void I_pdh_dll_PdhAddEnglishCounterW(CPU *c) {
    add_counter(c, 1);
}
void I_pdh_dll_PdhAddEnglishCounterA(CPU *c) {
    add_counter(c, 0);
}
// PdhCollectQueryData(hQuery): sample host CPU ticks; load = busy delta / total delta since the last sample
void I_pdh_dll_PdhCollectQueryData(CPU *c) {
    Query *query = PTR(A0);
    uint64_t busy_ticks[MAXCORES];
    uint64_t total_ticks[MAXCORES];
    int cores = query ? host_core_ticks(busy_ticks, total_ticks, MAXCORES) : 0;
    if (!cores) {
        RET(0);
        return;
    }
    pthread_mutex_lock(&query_mutex);
    double sum = 0;
    for (int i = 0; i < cores; i++) {
        uint64_t busy = busy_ticks[i];
        uint64_t total = total_ticks[i];
        if (query->have && total > query->total[i])
            query->load[i] = 100.0 * (double)(busy - query->busy[i]) / (double)(total - query->total[i]);
        query->busy[i] = busy;
        query->total[i] = total;
        sum += query->load[i];
    }
    query->load[TOTAL_LOAD] = cores ? sum / cores : 0;
    query->have = 1;
    query->ncores = cores;
    pthread_mutex_unlock(&query_mutex);
    RET(0);
}
// PdhGetFormattedCounterValue(hCounter, format, *type, PDH_FMT_COUNTERVALUE*); PDH_FMT_LONG is the default
void I_pdh_dll_PdhGetFormattedCounterValue(CPU *c) {
    Counter *counter = PTR(A0);
    uint32_t format = (uint32_t)A1;
    double value = 0;
    if (counter && counter->query && counter->core != CORE_UNSUPPORTED) {
        pthread_mutex_lock(&query_mutex);
        if (counter->core == CORE_TOTAL)
            value = counter->query->load[TOTAL_LOAD];
        else if (counter->core < counter->query->ncores)
            value = counter->query->load[counter->core];
        pthread_mutex_unlock(&query_mutex);
    }
    if (A2)
        wr32(A2, 0);
    if (A3) {
        wr32(A3 + COUNTER_VALUE_STATUS, 0);   // PDH_CSTATUS_VALID_DATA
        wr32(A3 + 4, 0);
        if (format & PDH_FMT_DOUBLE)
            wrd(A3 + COUNTER_VALUE_VALUE, value);
        else if (format & PDH_FMT_LARGE)
            wr64(A3 + COUNTER_VALUE_VALUE, (uint64_t)(int64_t)(value + 0.5));
        else
            wr64(A3 + COUNTER_VALUE_VALUE, (uint64_t)(uint32_t)(int32_t)(value + 0.5));
    }
    RET(0);
}
void I_pdh_dll_PdhRemoveCounter(CPU *c) {
    RET(0);
}
