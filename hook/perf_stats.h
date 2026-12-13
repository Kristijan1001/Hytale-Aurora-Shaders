// Performance statistics for the Performance Overlay tab and the optional in-game overlay.
// Frame times are taken at every presented frame (the game's own frames; DLSS Frame Generation
// adds its frames on top). GPU, CPU and memory figures are sampled twice a second on a background
// thread, and only while the Performance Overlay tab or the overlay shows them.

#define PERF_RING 4096
#define PERF_WINDOW 10.0     // seconds of frames behind the averages and lows

typedef struct {
    double fps, fpsAvg, low1, low01, frameMs, frameWorst;
    int frames;
    double gpuUse, gpuMemUsed, gpuMemTotal, gpuTemp, gpuClock, gpuPower;
    int gpuSource;           // 0 none, 1 NVIDIA (NVML), 2 Windows GPU counters (any vendor)
    double cpuSystem, cpuGame, cpuRender;
    int cpuOk;
    double ramGame, ramUsed, ramTotal;
    int ramOk;
} PerfStats;

static double g_perfMs[PERF_RING], g_perfAt[PERF_RING];
static int g_perfHead, g_perfCount;
static double g_perfLast, g_perfNextUpdate, g_perfWantedUntil;
static volatile LONG g_perfVersion;   // bumps when g_perf changes, so the menu redraws
static PerfStats g_perf;
// The sampler does driver calls outside the lock. Only complete samples reach the render thread.
static PerfStats g_sample, g_published;
static CRITICAL_SECTION g_perfLock;
static double g_sampleUntil;
static int g_perfInitialized;

static int perf_requested(double now)
{
    EnterCriticalSection(&g_perfLock);
    int active = now < g_sampleUntil;
    LeaveCriticalSection(&g_perfLock);
    return active;
}

static void perf_publish(void)
{
    EnterCriticalSection(&g_perfLock);
    g_published = g_sample;
    LeaveCriticalSection(&g_perfLock);
}

static int perf_compare_desc(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? 1 : x > y ? -1 : 0;
}

// Frame rate, lows and frame times over the last PERF_WINDOW seconds. "1% low" is the average frame
// rate of the slowest 1% of frames, "0.1% low" of the slowest 0.1% (at least one frame each).
static void perf_update_frames(double now)
{
    static double sorted[PERF_RING];
    int n = 0, recent = 0;
    double sum = 0.0, recentSum = 0.0, worst = 0.0;
    for (int i = 0; i < g_perfCount; i++) {
        int index = (g_perfHead - 1 - i + PERF_RING) % PERF_RING;
        if (now - g_perfAt[index] > PERF_WINDOW) break;
        double ms = g_perfMs[index];
        sorted[n++] = ms;
        sum += ms;
        if (ms > worst) worst = ms;
        if (now - g_perfAt[index] <= 1.0) { recent++; recentSum += ms; }
    }
    if (n < 2 || sum <= 0.0) { g_perf.frames = 0; return; }
    qsort(sorted, n, sizeof(double), perf_compare_desc);
    int k1 = n / 100 > 0 ? n / 100 : 1, k01 = n / 1000 > 0 ? n / 1000 : 1;
    double slow1 = 0.0, slow01 = 0.0;
    for (int i = 0; i < k1; i++) slow1 += sorted[i];
    for (int i = 0; i < k01; i++) slow01 += sorted[i];
    g_perf.frames = n;
    g_perf.fpsAvg = n * 1000.0 / sum;
    g_perf.fps = recent > 0 && recentSum > 0.0 ? recent * 1000.0 / recentSum : g_perf.fpsAvg;
    g_perf.frameMs = sum / n;
    g_perf.frameWorst = worst;
    g_perf.low1 = 1000.0 * k1 / slow1;
    g_perf.low01 = 1000.0 * k01 / slow01;
}

static void perf_start_sampler(void);

// Asks for fresh figures for the next second (the menu or overlay calls this every frame it shows).
static void perf_want(void)
{
    g_perfWantedUntil = now_sec() + 1.0;
    if (!g_perfInitialized) {
        InitializeCriticalSection(&g_perfLock);
        g_perfInitialized = 1;
        perf_start_sampler();
    }
    EnterCriticalSection(&g_perfLock);
    g_sampleUntil = g_perfWantedUntil;
    LeaveCriticalSection(&g_perfLock);
}

#ifdef _WIN32
static HANDLE g_perfRenderThread;
#else
#include <sys/resource.h>
static pthread_t g_perfRenderThreadId;
static int g_perfRenderThreadKnown;
#endif

// Called once per presented frame, on the render thread.
static void perf_frame(void)
{
    double now = now_sec();
    if (g_perfLast > 0.0) {
        double ms = (now - g_perfLast) * 1000.0;
        if (ms > 0.0 && ms < 5000.0) {
            g_perfMs[g_perfHead] = ms;
            g_perfAt[g_perfHead] = now;
            g_perfHead = (g_perfHead + 1) % PERF_RING;
            if (g_perfCount < PERF_RING) g_perfCount++;
        }
    }
    g_perfLast = now;
#ifdef _WIN32
    if (!g_perfRenderThread) g_perfRenderThread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
#else
    if (!g_perfRenderThreadKnown) { g_perfRenderThreadId = pthread_self(); g_perfRenderThreadKnown = 1; }
#endif
    if (g_perfInitialized && now < g_perfWantedUntil && now >= g_perfNextUpdate) {
        EnterCriticalSection(&g_perfLock);
        g_perf = g_published;
        LeaveCriticalSection(&g_perfLock);
        perf_update_frames(now);
        g_perfNextUpdate = now + 0.5;
        InterlockedIncrement(&g_perfVersion);
    }
}

// ---- Background sampling (GPU, CPU, memory) -------------------------------------------------

typedef struct { unsigned gpu, memory; } PerfNvUtil;
typedef struct { unsigned long long total, free, used; } PerfNvMemory;
static struct {
    int ready;
    void *device;
    int (*utilization)(void *, PerfNvUtil *);
    int (*memory)(void *, PerfNvMemory *);
    int (*temperature)(void *, int, unsigned *);
    int (*clock)(void *, int, unsigned *);
    int (*power)(void *, unsigned *);
} g_perfNv;

#ifdef _WIN32
static void *perf_symbol(void *library, const char *name) { return (void *)GetProcAddress((HMODULE)library, name); }
#else
static void *linux_real_dlsym(void *handle, const char *name);
static void *perf_symbol(void *library, const char *name) { return library ? linux_real_dlsym(library, name) : NULL; }
#endif

// NVIDIA's management library ships with the driver (nvml.dll / libnvidia-ml.so.1).
static void perf_nvml_init(void)
{
    if (g_perfNv.ready) return;
    g_perfNv.ready = -1;
#ifdef _WIN32
    void *library = LoadLibraryExW(L"nvml.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) library = LoadLibraryW(L"C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
#elif defined(__APPLE__)
    void *library = NULL;
#else
    void *library = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
#endif
    if (!library) return;
    int (*init)(void) = (int (*)(void))perf_symbol(library, "nvmlInit_v2");
    int (*handle)(unsigned, void **) = (int (*)(unsigned, void **))perf_symbol(library, "nvmlDeviceGetHandleByIndex_v2");
    g_perfNv.utilization = (int (*)(void *, PerfNvUtil *))perf_symbol(library, "nvmlDeviceGetUtilizationRates");
    g_perfNv.memory = (int (*)(void *, PerfNvMemory *))perf_symbol(library, "nvmlDeviceGetMemoryInfo");
    g_perfNv.temperature = (int (*)(void *, int, unsigned *))perf_symbol(library, "nvmlDeviceGetTemperature");
    g_perfNv.clock = (int (*)(void *, int, unsigned *))perf_symbol(library, "nvmlDeviceGetClockInfo");
    g_perfNv.power = (int (*)(void *, unsigned *))perf_symbol(library, "nvmlDeviceGetPowerUsage");
    if (!init || !handle || !g_perfNv.utilization || init() != 0 || handle(0, &g_perfNv.device) != 0) return;
    g_perfNv.ready = 1;
    logf_("performance: GPU statistics from NVIDIA NVML");
}

static int perf_nvml_sample(void)
{
    perf_nvml_init();
    if (g_perfNv.ready != 1) return 0;
    PerfNvUtil use;
    if (g_perfNv.utilization(g_perfNv.device, &use) != 0) return 0;
    g_sample.gpuUse = use.gpu;
    PerfNvMemory memory;
    if (g_perfNv.memory && g_perfNv.memory(g_perfNv.device, &memory) == 0) {
        g_sample.gpuMemUsed = memory.used / 1073741824.0;
        g_sample.gpuMemTotal = memory.total / 1073741824.0;
    }
    unsigned value;
    g_sample.gpuTemp = g_perfNv.temperature && g_perfNv.temperature(g_perfNv.device, 0, &value) == 0 ? value : -1.0;
    g_sample.gpuClock = g_perfNv.clock && g_perfNv.clock(g_perfNv.device, 0, &value) == 0 ? value : -1.0;
    g_sample.gpuPower = g_perfNv.power && g_perfNv.power(g_perfNv.device, &value) == 0 ? value / 1000.0 : -1.0;
    g_sample.gpuSource = 1;
    return 1;
}

#ifdef _WIN32
// Any GPU: Windows' "GPU Engine" counters (the figures Task Manager shows), from pdh.dll.
typedef struct { DWORD status; DWORD padding; double value; } PerfPdhValue;
typedef struct { wchar_t *name; PerfPdhValue value; } PerfPdhItem;
static struct {
    int ready;
    void *query, *engine, *memory;
    long (WINAPI *collect)(void *);
    long (WINAPI *array)(void *, DWORD, DWORD *, DWORD *, PerfPdhItem *);
} g_perfPdh;

static double perf_pdh_sum(void *counter, int maximumPerEngine)
{
    DWORD size = 0, count = 0;
    if (g_perfPdh.array(counter, 0x200, &size, &count, NULL) != (long)0x800007D2 || !size) return -1.0;
    PerfPdhItem *items = (PerfPdhItem *)malloc(size);
    double total = -1.0;
    if (items && g_perfPdh.array(counter, 0x200, &size, &count, items) == 0) {
        total = 0.0;
        for (DWORD i = 0; i < count; i++) if (items[i].value.status <= 1) total += items[i].value.value;
        if (maximumPerEngine && total > 100.0) total = 100.0;
    }
    free(items);
    return total;
}

static int perf_pdh_sample(void)
{
    if (!g_perfPdh.ready) {
        g_perfPdh.ready = -1;
        HMODULE library = LoadLibraryExW(L"pdh.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library) return 0;
        long (WINAPI *open)(const wchar_t *, DWORD_PTR, void **) = (void *)GetProcAddress(library, "PdhOpenQueryW");
        long (WINAPI *add)(void *, const wchar_t *, DWORD_PTR, void **) = (void *)GetProcAddress(library, "PdhAddEnglishCounterW");
        g_perfPdh.collect = (void *)GetProcAddress(library, "PdhCollectQueryData");
        g_perfPdh.array = (void *)GetProcAddress(library, "PdhGetFormattedCounterArrayW");
        if (!open || !add || !g_perfPdh.collect || !g_perfPdh.array || open(NULL, 0, &g_perfPdh.query) != 0) return 0;
        if (add(g_perfPdh.query, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &g_perfPdh.engine) != 0) return 0;
        add(g_perfPdh.query, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &g_perfPdh.memory);
        g_perfPdh.collect(g_perfPdh.query);
        g_perfPdh.ready = 1;
        logf_("performance: GPU usage from Windows GPU counters");
        return 0;   // rates need two samples
    }
    if (g_perfPdh.ready != 1 || g_perfPdh.collect(g_perfPdh.query) != 0) return 0;
    double use = perf_pdh_sum(g_perfPdh.engine, 1);
    if (use < 0.0) return 0;
    g_sample.gpuUse = use;
    double memory = g_perfPdh.memory ? perf_pdh_sum(g_perfPdh.memory, 0) : -1.0;
    g_sample.gpuMemUsed = memory >= 0.0 ? memory / 1073741824.0 : -1.0;
    g_sample.gpuMemTotal = -1.0;
    g_sample.gpuTemp = g_sample.gpuClock = g_sample.gpuPower = -1.0;
    g_sample.gpuSource = 2;
    return 1;
}

static uint64_t perf_filetime(FILETIME time) { return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime; }

typedef struct { DWORD cb, PageFaultCount; SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage,
                 QuotaPagedPoolUsage, QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage,
                 PeakPagefileUsage, PrivateUsage; } PerfProcessMemory;

static void perf_sample_system(double seconds)
{
    static uint64_t lastIdle, lastKernel, lastUser, lastProcess, lastThread;
    static int primed;
    static BOOL (WINAPI *processMemory)(HANDLE, PerfProcessMemory *, DWORD);
    FILETIME idle, kernel, user, created, exited, processKernel, processUser, threadKernel, threadUser;
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    int cores = info.dwNumberOfProcessors > 0 ? (int)info.dwNumberOfProcessors : 1;
    if (GetSystemTimes(&idle, &kernel, &user) && GetProcessTimes(GetCurrentProcess(), &created, &exited, &processKernel, &processUser)) {
        uint64_t idleNow = perf_filetime(idle), kernelNow = perf_filetime(kernel), userNow = perf_filetime(user);
        uint64_t processNow = perf_filetime(processKernel) + perf_filetime(processUser), threadNow = 0;
        if (g_perfRenderThread && GetThreadTimes(g_perfRenderThread, &created, &exited, &threadKernel, &threadUser))
            threadNow = perf_filetime(threadKernel) + perf_filetime(threadUser);
        if (primed && seconds > 0) {
            double busy = (double)((kernelNow - lastKernel) + (userNow - lastUser));
            double wall = seconds * 1.0e7;
            g_sample.cpuSystem = busy > 0.0 ? 100.0 * (busy - (double)(idleNow - lastIdle)) / busy : 0.0;
            g_sample.cpuGame = 100.0 * (double)(processNow - lastProcess) / (wall * cores);
            g_sample.cpuRender = threadNow ? 100.0 * (double)(threadNow - lastThread) / wall : -1.0;
            g_sample.cpuOk = 1;
        }
        lastIdle = idleNow; lastKernel = kernelNow; lastUser = userNow; lastProcess = processNow; lastThread = threadNow;
        primed = 1;
    }
    if (!processMemory) processMemory = (void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32GetProcessMemoryInfo");
    PerfProcessMemory memory = {sizeof memory};
    MEMORYSTATUSEX system = {sizeof system};
    if (processMemory && processMemory(GetCurrentProcess(), &memory, sizeof memory) && GlobalMemoryStatusEx(&system)) {
        g_sample.ramGame = memory.PrivateUsage / 1073741824.0;
        g_sample.ramTotal = system.ullTotalPhys / 1073741824.0;
        g_sample.ramUsed = (system.ullTotalPhys - system.ullAvailPhys) / 1073741824.0;
        g_sample.ramOk = 1;
    }
}

static DWORD WINAPI perf_sampler(void *unused)
{
    (void)unused;
    double last = now_sec();
    for (;;) {
        Sleep(500);
        double now = now_sec();
        if (!perf_requested(now)) { last = 0; continue; }
        if (!perf_nvml_sample() && g_perfNv.ready != 1) perf_pdh_sample();
        perf_sample_system(last ? now - last : 0);
        last = now;
        perf_publish();
    }
    return 0;
}

static void perf_start_sampler(void)
{
    static volatile LONG started;
    if (InterlockedExchange(&started, 1)) return;
    HANDLE thread = CreateThread(NULL, 0, perf_sampler, NULL, 0, NULL);
    if (thread) CloseHandle(thread);
}
#else
// Linux and macOS: NVML on Linux for the GPU; CPU from the process and render-thread clocks and,
// on Linux, /proc/stat; memory from /proc on Linux.
static void perf_sample_system(double seconds)
{
    static double lastProcess, lastThread;
    static unsigned long long lastBusy, lastTotal;
    static int primed;
    struct timespec process, thread;
#ifdef __APPLE__
    int haveThread = 0;   // macOS has no per-thread CPU clock for another thread
    (void)thread;
#else
    clockid_t threadClock;
    int haveThread = g_perfRenderThreadKnown && pthread_getcpuclockid(g_perfRenderThreadId, &threadClock) == 0
                     && clock_gettime(threadClock, &thread) == 0;
#endif
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &process);
    double processNow = process.tv_sec + process.tv_nsec * 1e-9, threadNow = haveThread ? thread.tv_sec + thread.tv_nsec * 1e-9 : 0.0;
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (cores < 1) cores = 1;
    unsigned long long busy = 0, total = 0;
    FILE *stat = fopen("/proc/stat", "r");
    if (stat) {
        unsigned long long value[8] = {0};
        if (fscanf(stat, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &value[0], &value[1], &value[2], &value[3],
                   &value[4], &value[5], &value[6], &value[7]) == 8) {
            for (int i = 0; i < 8; i++) total += value[i];
            busy = total - value[3] - value[4];
        }
        fclose(stat);
    }
    if (primed && seconds > 0.0) {
        g_sample.cpuGame = 100.0 * (processNow - lastProcess) / (seconds * cores);
        g_sample.cpuRender = haveThread ? 100.0 * (threadNow - lastThread) / seconds : -1.0;
        g_sample.cpuSystem = total > lastTotal ? 100.0 * (double)(busy - lastBusy) / (double)(total - lastTotal) : -1.0;
        g_sample.cpuOk = 1;
    }
    lastProcess = processNow; lastThread = threadNow; lastBusy = busy; lastTotal = total; primed = 1;
    FILE *status = fopen("/proc/self/status", "r"), *info = fopen("/proc/meminfo", "r");
    double rssKb = -1.0, totalKb = -1.0, availableKb = -1.0;
    char line[256];
    while (status && fgets(line, sizeof line, status)) sscanf(line, "VmRSS: %lf", &rssKb);
    while (info && fgets(line, sizeof line, info)) { sscanf(line, "MemTotal: %lf", &totalKb); sscanf(line, "MemAvailable: %lf", &availableKb); }
    if (status) fclose(status);
    if (info) fclose(info);
    if (rssKb >= 0.0 && totalKb > 0.0 && availableKb >= 0.0) {
        g_sample.ramGame = rssKb / 1048576.0;
        g_sample.ramTotal = totalKb / 1048576.0;
        g_sample.ramUsed = (totalKb - availableKb) / 1048576.0;
        g_sample.ramOk = 1;
    }
}

static void *perf_sampler(void *unused)
{
    (void)unused;
    double last = now_sec();
    for (;;) {
        usleep(500000);
        double now = now_sec();
        if (!perf_requested(now)) { last = 0; continue; }
        perf_nvml_sample();
        perf_sample_system(last ? now - last : 0);
        last = now;
        perf_publish();
    }
    return NULL;
}

static void perf_start_sampler(void)
{
    static volatile LONG started;
    if (InterlockedExchange(&started, 1)) return;
    pthread_t thread;
    if (pthread_create(&thread, NULL, perf_sampler, NULL) == 0) pthread_detach(thread);
}
#endif

// ---- Text for the menu rows and the overlay ------------------------------------------------

static int perf_framegen_factor(void)
{
#if AU_HAS_FRAMEGEN
    if (g_framegenState == 1 && g_setFrameGen > 0) return g_setFrameGen == 5 ? 6 : g_setFrameGen + 1;
#endif
    return 1;
}

static const wchar_t *perf_limit(void)
{
    if (g_perf.frames < 10) return L"measuring...";
    if (g_perf.gpuSource && g_perf.gpuUse >= 92.0) return L"GPU";
    if (g_perf.cpuOk && g_perf.cpuRender >= 85.0) return L"CPU (game's render thread)";
    if (g_perf.gpuSource && g_perf.gpuUse < 80.0 && g_perf.cpuOk && g_perf.cpuRender >= 0 && g_perf.cpuRender < 70.0)
        return L"frame limit / VSync, or the game itself";
    return L"undetermined";
}

static void perf_text(const char *define, wchar_t *out, int cap)
{
    out[0] = 0;
    if (g_perf.frames < 2 && strcmp(define, "!PERF_RENDER")) { _snwprintf(out, cap, L"measuring..."); out[cap - 1] = 0; return; }
    if (!strcmp(define, "!PERF_FPS")) {
        int factor = perf_framegen_factor();
        if (factor > 1) _snwprintf(out, cap, L"%.0f FPS  (10 s avg %.0f; ~%.0f shown with FG %dx)", g_perf.fps, g_perf.fpsAvg, g_perf.fps * factor, factor);
        else _snwprintf(out, cap, L"%.0f FPS  (10 s avg %.0f)", g_perf.fps, g_perf.fpsAvg);
    } else if (!strcmp(define, "!PERF_LOWS")) {
        _snwprintf(out, cap, L"%.0f / %.0f FPS", g_perf.low1, g_perf.low01);
    } else if (!strcmp(define, "!PERF_FRAMETIME")) {
        _snwprintf(out, cap, L"%.1f ms avg, worst %.1f ms", g_perf.frameMs, g_perf.frameWorst);
    } else if (!strcmp(define, "!PERF_GPU")) {
        if (!g_perf.gpuSource) _snwprintf(out, cap, L"n/a");
        else if (g_perf.gpuSource == 1)
            _snwprintf(out, cap, L"%.0f%%  %.0f MHz  %.0f\x00B0" L"C  %.0f W", g_perf.gpuUse, g_perf.gpuClock, g_perf.gpuTemp, g_perf.gpuPower);
        else _snwprintf(out, cap, L"%.0f%% (3D engine)", g_perf.gpuUse);
    } else if (!strcmp(define, "!PERF_VRAM")) {
        if (g_perf.gpuSource && g_perf.gpuMemUsed >= 0.0 && g_perf.gpuMemTotal > 0.0)
            _snwprintf(out, cap, L"%.1f / %.1f GB", g_perf.gpuMemUsed, g_perf.gpuMemTotal);
        else if (g_perf.gpuSource && g_perf.gpuMemUsed >= 0.0) _snwprintf(out, cap, L"%.1f GB used", g_perf.gpuMemUsed);
        else _snwprintf(out, cap, L"n/a");
    } else if (!strcmp(define, "!PERF_CPU")) {
        if (!g_perf.cpuOk) _snwprintf(out, cap, L"measuring...");
        else if (g_perf.cpuSystem < 0) _snwprintf(out, cap, L"game %.0f%%", g_perf.cpuGame);
        else if (g_perf.cpuRender >= 0.0)
            _snwprintf(out, cap, L"%.0f%% total, game %.0f%%, render thread %.0f%%", g_perf.cpuSystem, g_perf.cpuGame, g_perf.cpuRender);
        else _snwprintf(out, cap, L"%.0f%% total, game %.0f%%", g_perf.cpuSystem, g_perf.cpuGame);
    } else if (!strcmp(define, "!PERF_RAM")) {
        if (g_perf.ramOk) _snwprintf(out, cap, L"game %.1f GB, system %.1f / %.1f GB", g_perf.ramGame, g_perf.ramUsed, g_perf.ramTotal);
        else _snwprintf(out, cap, L"n/a");
    } else if (!strcmp(define, "!PERF_RENDER")) {
        int width = 0, height = 0, physical = 0;
#if AU_HAS_DLSS
        #ifdef _WIN32
        if (g_real)
#endif
            physical = render_physical_size(&width, &height);
#elif defined(_WIN32)
        RECT client;
        if (g_gameHwnd && GetClientRect(g_gameHwnd, &client)) { width = client.right; height = client.bottom; physical = width > 0 && height > 0; }
#endif
#if defined(_WIN32) || AU_HAS_DLSS
        int scale = g_renderAppliedScale;
#else
        int scale = 100;   // no DLSS in this build: the game renders at the window size
#endif
        if (scale < 100 && physical)
            _snwprintf(out, cap, L"%dx%d \x2192 %dx%d (%d%%, DLSS)", (width * scale + 50) / 100,
                       (height * scale + 50) / 100, width, height, scale);
        else if (physical) _snwprintf(out, cap, L"%dx%d (native)", width, height);
        else _snwprintf(out, cap, L"n/a");
    } else if (!strcmp(define, "!PERF_LIMIT")) {
        _snwprintf(out, cap, L"%ls", perf_limit());
    }
    out[cap - 1] = 0;
}
