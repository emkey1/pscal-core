/* SystemInfo: the machine's CPUs and GPUs as text, so a program can size its work.
 *
 *   SystemInfo()      every fact, one `key=value` per line, with no line break after the last
 *   SystemInfo(key)   the value of one key, or '' when there is no such key
 *
 * Counts are always present and are 0 when the system does not say; names are present
 * only when known. The facts are gathered once per process: the hardware does not change
 * while a program runs. docs/pscal_vm_builtins.md lists the keys. */

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <mach/mach.h>
#if !TARGET_OS_OSX
#include <os/proc.h>
#endif
#endif
#if defined(__linux__)
#include <sys/sysinfo.h>
#endif

#include "core/utils.h"
#include "backend_ast/builtin.h"

#define SI_MAX_TYPES 8
#define SI_MAX_GPUS 8
#define SI_MAX_NODES 64

typedef struct {
    char name[96];
    int cores;     /* physical cores of this type */
    int threads;   /* logical CPUs of this type */
    int mhz;       /* highest clock, 0 when unknown */
    bool efficiency;
} SiCpuType;

typedef struct {
    char name[128];
    char vendor[32];
    int cores;         /* 0 when unknown */
    long long mem_mb;  /* memory it can use, 0 when unknown */
    long long shared_mb; /* system memory it can also map, 0 when unknown */
    bool unified;      /* shares the CPU's memory */
    int numa;          /* the NUMA node it is attached to, -1 when unknown */
} SiGpu;

typedef struct {
    char cpus[256];    /* as the kernel lists them: "0-15,32-47" */
    long long mem_mb;
} SiNode;

typedef struct {
    char *buf;
    size_t len, cap;
} SiText;

static void siAppend(SiText *t, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char line[512];
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
    if (t->len + (size_t)n + 1 > t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 1024;
        while (cap < t->len + (size_t)n + 1) cap *= 2;
        char *nb = realloc(t->buf, cap);
        if (!nb) return;
        t->buf = nb;
        t->cap = cap;
    }
    memcpy(t->buf + t->len, line, (size_t)n);
    t->len += (size_t)n;
    t->buf[t->len] = '\0';
}

/* A value never holds a line break or leads with blanks: the text is one fact a line. */
static void siClean(char *s) {
    char *start = s;
    while (*start && isspace((unsigned char)*start)) start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
    for (char *p = s; *p; p++) {
        if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    }
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
}

static void siCopy(char *dst, size_t cap, const char *src) {
    if (!src) return;
    snprintf(dst, cap, "%s", src);
    siClean(dst);
}

#if defined(__linux__)
static bool siReadFile(const char *path, char *buf, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' ')) buf[--n] = '\0';
    return true;
}

static long long siReadNumber(const char *path) {
    char buf[64];
    if (!siReadFile(path, buf, sizeof(buf))) return -1;
    char *end = NULL;
    long long v = strtoll(buf, &end, 0);
    return end == buf ? -1 : v;
}

/* Is cpu in a list such as "0-3,8,10-11"? */
static bool siCpuInList(const char *list, int cpu) {
    const char *p = list;
    while (*p) {
        char *end = NULL;
        long a = strtol(p, &end, 10);
        if (end == p) break;
        long b = a;
        p = end;
        if (*p == '-') {
            b = strtol(p + 1, &end, 10);
            p = end;
        }
        if (cpu >= a && cpu <= b) return true;
        if (*p == ',') p++;
        else break;
    }
    return false;
}

static const char *siArmPartName(unsigned implementer, unsigned part) {
    if (implementer == 0x41) {
        switch (part) {
            case 0xd03: return "Cortex-A53";
            case 0xd04: return "Cortex-A35";
            case 0xd05: return "Cortex-A55";
            case 0xd07: return "Cortex-A57";
            case 0xd08: return "Cortex-A72";
            case 0xd09: return "Cortex-A73";
            case 0xd0a: return "Cortex-A75";
            case 0xd0b: return "Cortex-A76";
            case 0xd0c: return "Neoverse-N1";
            case 0xd0d: return "Cortex-A77";
            case 0xd40: return "Neoverse-V1";
            case 0xd41: return "Cortex-A78";
            case 0xd44: return "Cortex-X1";
            case 0xd46: return "Cortex-A510";
            case 0xd47: return "Cortex-A710";
            case 0xd48: return "Cortex-X2";
            case 0xd49: return "Neoverse-N2";
            case 0xd4b: return "Cortex-A78C";
            case 0xd4d: return "Cortex-A715";
            case 0xd4e: return "Cortex-X3";
            case 0xd4f: return "Neoverse-V2";
            case 0xd80: return "Cortex-A520";
            case 0xd81: return "Cortex-A720";
            case 0xd82: return "Cortex-X4";
            case 0xd84: return "Neoverse-V3";
            case 0xd85: return "Cortex-X925";
            case 0xd87: return "Cortex-A725";
            case 0xd8e: return "Neoverse-N3";
            default: break;
        }
    }
    return NULL;
}

typedef struct {
    char name[96];
    long long rank;     /* larger is faster */
    char core_id[64];   /* the CPUs that share this core, as the kernel lists them */
    int mhz;
    bool seen;
} SiLinuxCpu;

static void siLinuxCpus(char *model, size_t model_cap, int *logical, int *physical,
                        SiCpuType *types, int *ntypes) {
    enum { MAXCPU = 1024 };
    SiLinuxCpu *cpus = calloc(MAXCPU, sizeof(SiLinuxCpu));
    if (!cpus) return;
    int maxcpu = -1;

    /* /proc/cpuinfo: a name per processor (x86's "model name", or Arm's core part). */
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[512];
        int cur = -1;
        unsigned implementer = 0;
        while (fgets(line, sizeof(line), f)) {
            char *colon = strchr(line, ':');
            if (!colon) continue;
            char *val = colon + 1;
            while (*val == ' ' || *val == '\t') val++;
            val[strcspn(val, "\n")] = '\0';
            if (strncmp(line, "processor", 9) == 0) {
                cur = atoi(val);
                if (cur < 0 || cur >= MAXCPU) cur = -1;
                if (cur > maxcpu) maxcpu = cur;
            } else if (cur >= 0 && strncmp(line, "model name", 10) == 0) {
                siCopy(cpus[cur].name, sizeof(cpus[cur].name), val);
                if (!model[0]) siCopy(model, model_cap, val);
            } else if (cur >= 0 && strncmp(line, "CPU implementer", 15) == 0) {
                implementer = (unsigned)strtoul(val, NULL, 0);
            } else if (cur >= 0 && strncmp(line, "CPU part", 8) == 0 && !cpus[cur].name[0]) {
                unsigned part = (unsigned)strtoul(val, NULL, 0);
                const char *nm = siArmPartName(implementer, part);
                if (nm) snprintf(cpus[cur].name, sizeof(cpus[cur].name), "%s", nm);
                else snprintf(cpus[cur].name, sizeof(cpus[cur].name), "0x%02x/0x%03x", implementer, part);
            }
        }
        fclose(f);
    }

    char hybrid_core[256] = "", hybrid_atom[256] = "";
    bool hybrid = siReadFile("/sys/devices/cpu_core/cpus", hybrid_core, sizeof(hybrid_core)) &&
                  siReadFile("/sys/devices/cpu_atom/cpus", hybrid_atom, sizeof(hybrid_atom));

    int online = 0;
    for (int c = 0; c < MAXCPU; c++) {
        char path[160];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d", c);
        if (access(path, F_OK) != 0) {
            if (c > maxcpu) break;
            continue;
        }
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", c);
        long long on = siReadNumber(path);
        if (on == 0) continue;
        SiLinuxCpu *cp = &cpus[c];
        cp->seen = true;
        online++;
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/core_cpus_list", c);
        if (!siReadFile(path, cp->core_id, sizeof(cp->core_id))) {
            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", c);
            if (!siReadFile(path, cp->core_id, sizeof(cp->core_id))) {
                snprintf(cp->core_id, sizeof(cp->core_id), "%d", c);
            }
        }
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        long long khz = siReadNumber(path);
        cp->mhz = khz > 0 ? (int)(khz / 1000) : 0;
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", c);
        long long cap = siReadNumber(path);
        if (hybrid) {
            cp->rank = siCpuInList(hybrid_core, c) ? 2 : (siCpuInList(hybrid_atom, c) ? 1 : 0);
        } else if (cap > 0) {
            cp->rank = cap;
        } else {
            cp->rank = cp->mhz;
        }
        if (!cp->name[0]) snprintf(cp->name, sizeof(cp->name), "CPU");
    }
    if (online == 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        *logical = n > 0 ? (int)n : 1;
        *physical = *logical;
        free(cpus);
        return;
    }
    *logical = online;

    /* A type is a kind of core: its name, and on Intel's hybrid chips which of the two kinds
     * (both kinds there share one model name). Speed alone does not make a kind: the kernel
     * can rate identical cores of one cluster at several capacities. The fastest of a kind
     * orders the kinds. A core counts once however many threads it runs. */
    int nt = 0;
    long long ranks[SI_MAX_TYPES];
    int phys_total = 0;
    for (int c = 0; c < MAXCPU; c++) {
        if (!cpus[c].seen) continue;
        int t;
        for (t = 0; t < nt; t++) {
            if (strcmp(types[t].name, cpus[c].name) == 0 && (!hybrid || ranks[t] == cpus[c].rank)) break;
        }
        if (t == nt) {
            if (nt == SI_MAX_TYPES) t = nt - 1;
            else {
                memset(&types[nt], 0, sizeof(types[nt]));
                siCopy(types[nt].name, sizeof(types[nt].name), cpus[c].name);
                ranks[nt] = cpus[c].rank;
                nt++;
            }
        }
        types[t].threads++;
        if (cpus[c].rank > ranks[t]) ranks[t] = cpus[c].rank;
        if (cpus[c].mhz > types[t].mhz) types[t].mhz = cpus[c].mhz;
        bool first_of_core = true;
        for (int d = 0; d < c; d++) {
            if (cpus[d].seen && strcmp(cpus[d].core_id, cpus[c].core_id) == 0) {
                first_of_core = false;
                break;
            }
        }
        if (first_of_core) {
            types[t].cores++;
            phys_total++;
        }
    }
    /* Fastest first. */
    for (int i = 1; i < nt; i++) {
        for (int j = i; j > 0 && ranks[j] > ranks[j - 1]; j--) {
            long long r = ranks[j]; ranks[j] = ranks[j - 1]; ranks[j - 1] = r;
            SiCpuType tmp = types[j]; types[j] = types[j - 1]; types[j - 1] = tmp;
        }
    }
    if (hybrid && nt >= 1) {
        for (int t = 0; t < nt; t++) {
            if (ranks[t] == 2 && !strstr(types[t].name, "(P-core)")) {
                strncat(types[t].name, " (P-core)", sizeof(types[t].name) - strlen(types[t].name) - 1);
            } else if (ranks[t] == 1 && !strstr(types[t].name, "(E-core)")) {
                strncat(types[t].name, " (E-core)", sizeof(types[t].name) - strlen(types[t].name) - 1);
            }
        }
    }
    for (int t = 1; t < nt; t++) types[t].efficiency = true;
    *ntypes = nt;
    *physical = phys_total;
    if (!model[0]) {
        size_t used = 0;
        for (int t = 0; t < nt && used + 1 < model_cap; t++) {
            int n = snprintf(model + used, model_cap - used, "%s%dx %s", t ? " + " : "",
                             types[t].cores, types[t].name);
            if (n < 0) break;
            used += (size_t)n;
        }
    }
    free(cpus);
}

/* NVIDIA's management library, when the driver installed it: the only place a core
 * count is published on Linux. */
typedef int (*SiNvmlInit)(void);
typedef int (*SiNvmlCount)(unsigned *);
typedef int (*SiNvmlHandle)(unsigned, void **);
typedef int (*SiNvmlName)(void *, char *, unsigned);
typedef int (*SiNvmlCores)(void *, unsigned *);
typedef struct { unsigned long long total, free, used; } SiNvmlMemory;
typedef int (*SiNvmlMem)(void *, SiNvmlMemory *);

static int siLinuxNvidia(SiGpu *gpus, int max) {
    void *lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return 0;
    SiNvmlInit init = (SiNvmlInit)dlsym(lib, "nvmlInit_v2");
    SiNvmlCount count = (SiNvmlCount)dlsym(lib, "nvmlDeviceGetCount_v2");
    SiNvmlHandle handle = (SiNvmlHandle)dlsym(lib, "nvmlDeviceGetHandleByIndex_v2");
    SiNvmlName name = (SiNvmlName)dlsym(lib, "nvmlDeviceGetName");
    SiNvmlCores cores = (SiNvmlCores)dlsym(lib, "nvmlDeviceGetNumGpuCores");
    SiNvmlMem mem = (SiNvmlMem)dlsym(lib, "nvmlDeviceGetMemoryInfo");
    SiNvmlInit shutdown = (SiNvmlInit)dlsym(lib, "nvmlShutdown");
    int found = 0;
    unsigned n = 0;
    if (init && count && handle && init() == 0) {
        if (count(&n) == 0) {
            for (unsigned i = 0; i < n && found < max; i++) {
                void *dev = NULL;
                if (handle(i, &dev) != 0) continue;
                SiGpu *g = &gpus[found++];
                snprintf(g->vendor, sizeof(g->vendor), "NVIDIA");
                char buf[128] = "";
                if (name && name(dev, buf, sizeof(buf)) == 0) siCopy(g->name, sizeof(g->name), buf);
                unsigned c = 0;
                if (cores && cores(dev, &c) == 0) g->cores = (int)c;
                SiNvmlMemory m;
                int mrc = mem ? mem(dev, &m) : -1;
                if (mrc == 0 && m.total > 0) g->mem_mb = (long long)(m.total / (1024ull * 1024ull));
                /* NVML_ERROR_NOT_SUPPORTED: a GPU with no memory of its own, on the system's. */
                else if (mrc == 3) g->unified = true;
            }
        }
        if (shutdown) shutdown();
    }
    dlclose(lib);
    return found;
}

/* A PCI device's name from the pci.ids list pciutils installs, if it is there. */
static bool siPciName(unsigned vendor, unsigned device, char *out, size_t cap) {
    static const char *paths[] = {"/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids",
                                  "/usr/share/pci.ids", NULL};
    for (int i = 0; paths[i]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        char line[512];
        bool in_vendor = false;
        while (fgets(line, sizeof(line), f)) {
            if (line[0] == '#' || line[0] == '\n') continue;
            if (line[0] != '\t') {
                if (in_vendor) break;
                in_vendor = strtoul(line, NULL, 16) == vendor;
            } else if (in_vendor && line[1] != '\t' && strtoul(line + 1, NULL, 16) == device) {
                char *nm = line + 1;
                while (*nm && !isspace((unsigned char)*nm)) nm++;
                siCopy(out, cap, nm);
                fclose(f);
                return out[0] != '\0';
            }
        }
        fclose(f);
    }
    return false;
}

static const char *siVendorName(unsigned vendor) {
    switch (vendor) {
        case 0x10de: return "NVIDIA";
        case 0x1002: return "AMD";
        case 0x8086: return "Intel";
        case 0x13b5: return "ARM";
        case 0x5143: return "Qualcomm";
        case 0x1af4: return "Virtio";
        case 0x15ad: return "VMware";
        case 0x1234: return "QEMU";
        default: return NULL;
    }
}

/* An AMD GPU's compute units (what AMD calls its GPU cores) from the compute driver's
 * topology, found by the card's render node. 0 when the driver does not say. */
static int siLinuxAmdComputeUnits(const char *card) {
    char path[300];
    snprintf(path, sizeof(path), "/sys/class/drm/%s/device/drm", card);
    DIR *d = opendir(path);
    if (!d) return 0;
    long minor = -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "renderD", 7) == 0) minor = strtol(e->d_name + 7, NULL, 10);
    }
    closedir(d);
    if (minor < 0) return 0;
    d = opendir("/sys/class/kfd/kfd/topology/nodes");
    if (!d) return 0;
    int cus = 0;
    while ((e = readdir(d)) != NULL && cus == 0) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "/sys/class/kfd/kfd/topology/nodes/%.32s/properties", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char line[128];
        long simd = 0, per_cu = 0, render = -1;
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "simd_count ", 11) == 0) simd = strtol(line + 11, NULL, 10);
            else if (strncmp(line, "simd_per_cu ", 12) == 0) per_cu = strtol(line + 12, NULL, 10);
            else if (strncmp(line, "drm_render_minor ", 17) == 0) render = strtol(line + 17, NULL, 10);
        }
        fclose(f);
        if (render == minor && simd > 0 && per_cu > 0) cus = (int)(simd / per_cu);
    }
    closedir(d);
    return cus;
}

static int siLinuxGpus(SiGpu *gpus, int max) {
    int n = siLinuxNvidia(gpus, max);
    bool have_nvidia = n > 0;
    int nvidia_count = n;
    DIR *d = opendir("/sys/class/drm");
    if (!d) return n;
    struct dirent *e;
    char seen[SI_MAX_GPUS][64];
    int nseen = 0;
    while ((e = readdir(d)) != NULL && n < max) {
        /* card0, card1: not the connectors (card0-HDMI-A-1) or render nodes. */
        if (strncmp(e->d_name, "card", 4) != 0) continue;
        const char *p = e->d_name + 4;
        if (!*p) continue;
        bool digits = true;
        for (const char *q = p; *q; q++) if (!isdigit((unsigned char)*q)) digits = false;
        if (!digits) continue;
        char path[300], link[256];
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device", e->d_name);
        ssize_t ln = readlink(path, link, sizeof(link) - 1);
        if (ln > 0) {
            link[ln] = '\0';
            bool dup = false;
            for (int i = 0; i < nseen; i++) if (strcmp(seen[i], link) == 0) dup = true;
            if (dup) continue;
            if (nseen < SI_MAX_GPUS) snprintf(seen[nseen++], sizeof(seen[0]), "%.63s", link);
        }
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device/vendor", e->d_name);
        long long vendor = siReadNumber(path);
        if (vendor == 0x10de && have_nvidia) {
            /* Described by NVML already, which does not say which node it sits on: the
             * card does. With one NVIDIA GPU the two are the same device; with several,
             * nothing here pairs them safely, so their nodes stay unknown. */
            if (nvidia_count == 1) {
                snprintf(path, sizeof(path), "/sys/class/drm/%s/device/numa_node", e->d_name);
                long long node = siReadNumber(path);
                for (int i = 0; i < n; i++) {
                    if (strcmp(gpus[i].vendor, "NVIDIA") == 0) gpus[i].numa = node >= 0 ? (int)node : -2;
                }
            }
            continue;
        }
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device/device", e->d_name);
        long long device = siReadNumber(path);
        char driver[64] = "";
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device/driver", e->d_name);
        ln = readlink(path, link, sizeof(link) - 1);
        if (ln > 0) {
            link[ln] = '\0';
            const char *base = strrchr(link, '/');
            snprintf(driver, sizeof(driver), "%.63s", base ? base + 1 : link);
        }
        if (vendor <= 0 && !driver[0]) continue;
        SiGpu *g = &gpus[n++];
        const char *vn = vendor > 0 ? siVendorName((unsigned)vendor) : NULL;
        if (vn) snprintf(g->vendor, sizeof(g->vendor), "%s", vn);
        if (vendor > 0 && device > 0 &&
            siPciName((unsigned)vendor, (unsigned)device, g->name, sizeof(g->name))) {
            /* named */
        } else if (vn && driver[0]) {
            snprintf(g->name, sizeof(g->name), "%s (%s)", vn, driver);
        } else if (driver[0]) {
            snprintf(g->name, sizeof(g->name), "%s", driver);
        }
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device/mem_info_vram_total", e->d_name);
        long long vram = siReadNumber(path);
        if (vram > 0) g->mem_mb = vram / (1024 * 1024);
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device/mem_info_gtt_total", e->d_name);
        long long gtt = siReadNumber(path);
        if (gtt > 0) g->shared_mb = gtt / (1024 * 1024);
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device/numa_node", e->d_name);
        long long node = siReadNumber(path);
        g->numa = node >= 0 ? (int)node : -1;
        if (vendor == 0x1002) g->cores = siLinuxAmdComputeUnits(e->d_name);
    }
    closedir(d);
    return n;
}
/* The NUMA nodes: which CPUs and how much memory each has. A machine without NUMA has
 * node0 alone, or no node directory at all. */
static int siLinuxNuma(SiNode *nodes, int max) {
    int n = 0;
    for (int i = 0; i < 1024 && n < max; i++) {
        char path[128];
        snprintf(path, sizeof(path), "/sys/devices/system/node/node%d", i);
        if (access(path, F_OK) != 0) continue;
        SiNode *nd = &nodes[n++];
        snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist", i);
        if (!siReadFile(path, nd->cpus, sizeof(nd->cpus))) nd->cpus[0] = '\0';
        snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/meminfo", i);
        FILE *f = fopen(path, "r");
        if (f) {
            char line[160];
            while (fgets(line, sizeof(line), f)) {
                char *m = strstr(line, "MemTotal:");
                if (m) {
                    nd->mem_mb = strtoll(m + 9, NULL, 10) / 1024;
                    break;
                }
            }
            fclose(f);
        }
    }
    return n;
}

static long long siLinuxAvailableMb(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    char line[160];
    long long kb = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "MemAvailable:", 13) == 0) {
            kb = strtoll(line + 13, NULL, 10);
            break;
        }
    }
    fclose(f);
    return kb / 1024;
}
#endif /* __linux__ */

#if defined(__APPLE__)
static bool siSysctlString(const char *name, char *out, size_t cap) {
    size_t sz = cap;
    if (sysctlbyname(name, out, &sz, NULL, 0) != 0) return false;
    out[cap - 1] = '\0';
    siClean(out);
    return out[0] != '\0';
}

static long long siSysctlNumber(const char *name) {
    int64_t v64 = 0;
    size_t sz = sizeof(v64);
    if (sysctlbyname(name, &v64, &sz, NULL, 0) != 0) return -1;
    if (sz == sizeof(int32_t)) {
        int32_t v32;
        memcpy(&v32, &v64, sizeof(v32));
        return v32;
    }
    return (long long)v64;
}

#if !TARGET_OS_OSX
/* The GPU's name and memory budget from Metal. The library is opened here rather than
 * linked, so a program that never asks loads none of it. Only on iOS: on macOS a shell
 * forks, and a child forked while Objective-C is starting up in another thread is killed
 * by the runtime ("initialize may have been in progress in another thread when fork()
 * was called"). The I/O registry has what macOS needs without it. */
typedef void *(*SiMetalCreate)(void);
typedef void *(*SiSel)(const char *);
static void siAppleMetal(SiGpu *g) {
    void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY | RTLD_LOCAL);
    if (!metal) return;
    SiMetalCreate create = (SiMetalCreate)dlsym(metal, "MTLCreateSystemDefaultDevice");
    void *objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!create || !objc) return;
    SiSel sel = (SiSel)dlsym(objc, "sel_registerName");
    void *send = dlsym(objc, "objc_msgSend");
    if (!sel || !send) return;
    void *dev = create();
    if (!dev) return;
    void *nm = ((void *(*)(void *, void *))send)(dev, sel("name"));
    if (nm) {
        const char *s = ((const char *(*)(void *, void *))send)(nm, sel("UTF8String"));
        if (s && !g->name[0]) siCopy(g->name, sizeof(g->name), s);
    }
    unsigned long long ws = ((unsigned long long (*)(void *, void *))send)(dev, sel("recommendedMaxWorkingSetSize"));
    if (ws > 0) g->mem_mb = (long long)(ws / (1024ull * 1024ull));
    g->unified = ((signed char (*)(void *, void *))send)(dev, sel("hasUnifiedMemory")) != 0;
    ((void (*)(void *, void *))send)(dev, sel("release"));
}
#endif

#if TARGET_OS_OSX
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
/* The GPU's name and core count are in the I/O registry, which macOS lets any program
 * read. IOKit and CoreFoundation are opened here rather than linked, so a program that
 * never asks loads neither. The answer is kept, so a forked child asks only if its
 * parent never did. */
static void siAppleGpuCores(SiGpu *g) {
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY | RTLD_LOCAL);
    if (!iokit || !cf) return;
    CFMutableDictionaryRef (*matching)(const char *) = (CFMutableDictionaryRef (*)(const char *))dlsym(iokit, "IOServiceMatching");
    io_service_t (*first)(mach_port_t, CFDictionaryRef) = (io_service_t (*)(mach_port_t, CFDictionaryRef))dlsym(iokit, "IOServiceGetMatchingService");
    CFTypeRef (*prop)(io_registry_entry_t, CFStringRef, CFAllocatorRef, IOOptionBits) =
        (CFTypeRef (*)(io_registry_entry_t, CFStringRef, CFAllocatorRef, IOOptionBits))dlsym(iokit, "IORegistryEntryCreateCFProperty");
    kern_return_t (*release)(io_object_t) = (kern_return_t (*)(io_object_t))dlsym(iokit, "IOObjectRelease");
    CFStringRef (*mkstr)(CFAllocatorRef, const char *, CFStringEncoding) =
        (CFStringRef (*)(CFAllocatorRef, const char *, CFStringEncoding))dlsym(cf, "CFStringCreateWithCString");
    CFTypeID (*typeOf)(CFTypeRef) = (CFTypeID (*)(CFTypeRef))dlsym(cf, "CFGetTypeID");
    CFTypeID (*numType)(void) = (CFTypeID (*)(void))dlsym(cf, "CFNumberGetTypeID");
    CFTypeID (*strType)(void) = (CFTypeID (*)(void))dlsym(cf, "CFStringGetTypeID");
    Boolean (*strValue)(CFStringRef, char *, CFIndex, CFStringEncoding) =
        (Boolean (*)(CFStringRef, char *, CFIndex, CFStringEncoding))dlsym(cf, "CFStringGetCString");
    Boolean (*numValue)(CFNumberRef, CFNumberType, void *) = (Boolean (*)(CFNumberRef, CFNumberType, void *))dlsym(cf, "CFNumberGetValue");
    void (*cfRelease)(CFTypeRef) = (void (*)(CFTypeRef))dlsym(cf, "CFRelease");
    if (!matching || !first || !prop || !release || !mkstr || !typeOf || !numType || !numValue ||
        !strType || !strValue || !cfRelease) return;
    io_service_t svc = first(0, matching("IOAccelerator"));
    if (!svc) return;
    CFStringRef key = mkstr(NULL, "gpu-core-count", kCFStringEncodingUTF8);
    if (key) {
        CFTypeRef v = prop(svc, key, NULL, 0);
        if (v) {
            int n = 0;
            if (typeOf(v) == numType() && numValue((CFNumberRef)v, kCFNumberIntType, &n) && n > 0) g->cores = n;
            cfRelease(v);
        }
        cfRelease(key);
    }
    key = mkstr(NULL, "model", kCFStringEncodingUTF8);
    if (key) {
        CFTypeRef v = prop(svc, key, NULL, 0);
        if (v) {
            char buf[128];
            if (typeOf(v) == strType() && strValue((CFStringRef)v, buf, sizeof(buf), kCFStringEncodingUTF8)) {
                siCopy(g->name, sizeof(g->name), buf);
            }
            cfRelease(v);
        }
        cfRelease(key);
    }
    CFTypeRef (*search)(io_registry_entry_t, const io_name_t, CFStringRef, CFAllocatorRef, IOOptionBits) =
        (CFTypeRef (*)(io_registry_entry_t, const io_name_t, CFStringRef, CFAllocatorRef, IOOptionBits))dlsym(iokit, "IORegistryEntrySearchCFProperty");
    key = mkstr(NULL, "VRAM,totalMB", kCFStringEncodingUTF8);
    if (key && search) {
        /* A discrete GPU's own memory, on the PCI device the accelerator hangs from. */
        CFTypeRef v = search(svc, kIOServicePlane, key, NULL, kIORegistryIterateRecursively | kIORegistryIterateParents);
        if (v) {
            long long mb = 0;
            if (typeOf(v) == numType() && numValue((CFNumberRef)v, kCFNumberLongLongType, &mb) && mb > 0) g->mem_mb = mb;
            cfRelease(v);
        }
    }
    if (key) cfRelease(key);
    release(svc);
}
#endif

/* Memory a program could take now without the system paging: free, plus what the system
 * would give up at once (inactive, purgeable and speculative pages). In the iOS app it is
 * the app's own allowance, which is what the system lets it use. */
static long long siAppleAvailableMb(void) {
#if !TARGET_OS_OSX
    if (__builtin_available(iOS 13.0, *)) {
        size_t avail = os_proc_available_memory();
        if (avail > 0) return (long long)(avail / (1024u * 1024u));
    }
#endif
    vm_statistics64_data_t vs;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    mach_port_t host = mach_host_self();
    kern_return_t kr = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vs, &count);
    mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) return 0;
    vm_size_t page = 0;
    if (host_page_size(mach_host_self(), &page) != KERN_SUCCESS || page == 0) page = 4096;
    unsigned long long pages = (unsigned long long)vs.free_count + vs.inactive_count +
                               vs.purgeable_count + vs.speculative_count;
    return (long long)(pages * page / (1024ull * 1024ull));
}

static void siAppleCpus(char *model, size_t model_cap, int *logical, int *physical,
                        SiCpuType *types, int *ntypes) {
    siSysctlString("machdep.cpu.brand_string", model, model_cap);
    long long v = siSysctlNumber("hw.logicalcpu");
    *logical = v > 0 ? (int)v : 0;
    v = siSysctlNumber("hw.physicalcpu");
    *physical = v > 0 ? (int)v : *logical;
    long long levels = siSysctlNumber("hw.nperflevels");
    int nt = 0;
    for (int i = 0; i < levels && nt < SI_MAX_TYPES; i++) {
        char key[64];
        SiCpuType *t = &types[nt];
        memset(t, 0, sizeof(*t));
        snprintf(key, sizeof(key), "hw.perflevel%d.physicalcpu", i);
        long long c = siSysctlNumber(key);
        if (c <= 0) continue;
        t->cores = (int)c;
        snprintf(key, sizeof(key), "hw.perflevel%d.logicalcpu", i);
        long long l = siSysctlNumber(key);
        t->threads = l > 0 ? (int)l : t->cores;
        snprintf(key, sizeof(key), "hw.perflevel%d.name", i);
        if (!siSysctlString(key, t->name, sizeof(t->name))) {
            snprintf(t->name, sizeof(t->name), i == 0 ? "Performance" : "Efficiency");
        }
        /* Apple names its kinds, and a chip may have two fast kinds and no efficiency
         * cores at all, so the slower kind is not on that account one. */
        t->efficiency = strcasestr(t->name, "efficiency") != NULL;
        nt++;
    }
    if (nt == 0 && *physical > 0) {
        /* One kind of core (an Intel Mac). */
        siCopy(types[0].name, sizeof(types[0].name), model[0] ? model : "CPU");
        types[0].cores = *physical;
        types[0].threads = *logical;
        long long hz = siSysctlNumber("hw.cpufrequency_max");
        types[0].mhz = hz > 0 ? (int)(hz / 1000000) : 0;
        nt = 1;
    }
    *ntypes = nt;
}
#endif /* __APPLE__ */

static char *gSiText = NULL;
static size_t gSiSplit = 0;   /* where the live memory.available.mb line goes */
static pthread_once_t gSiOnce = PTHREAD_ONCE_INIT;

static long long siAvailableMb(void) {
#if defined(__APPLE__)
    return siAppleAvailableMb();
#elif defined(__linux__)
    return siLinuxAvailableMb();
#else
    return 0;
#endif
}

static void siBuild(void) {
    char model[160] = "";
    int logical = 0, physical = 0, ntypes = 0, ngpus = 0;
    long long mem_mb = 0;
    SiCpuType types[SI_MAX_TYPES];
    SiGpu gpus[SI_MAX_GPUS];
    SiNode nodes[SI_MAX_NODES];
    int nnodes = 0;
    memset(types, 0, sizeof(types));
    memset(gpus, 0, sizeof(gpus));
    memset(nodes, 0, sizeof(nodes));
    for (int i = 0; i < SI_MAX_GPUS; i++) gpus[i].numa = -1;
    const char *os = "unknown";

#if defined(__APPLE__)
#if TARGET_OS_OSX
    os = "macos";
#elif TARGET_OS_IOS
    os = "ios";
#endif
    siAppleCpus(model, sizeof(model), &logical, &physical, types, &ntypes);
    long long bytes = siSysctlNumber("hw.memsize");
    if (bytes > 0) mem_mb = bytes / (1024 * 1024);
    SiGpu *g = &gpus[0];
#if TARGET_OS_OSX
    siAppleGpuCores(g);
    /* Apple's own GPUs share the system's memory. */
    if (strncmp(g->name, "Apple", 5) == 0) g->unified = true;
#else
    siAppleMetal(g);
#endif
    if (g->name[0] || g->cores > 0) {
        if (strncmp(g->name, "Apple", 5) == 0 || g->unified) snprintf(g->vendor, sizeof(g->vendor), "Apple");
        else if (strstr(g->name, "AMD") || strstr(g->name, "Radeon")) snprintf(g->vendor, sizeof(g->vendor), "AMD");
        else if (strstr(g->name, "Intel")) snprintf(g->vendor, sizeof(g->vendor), "Intel");
        else if (strstr(g->name, "NVIDIA")) snprintf(g->vendor, sizeof(g->vendor), "NVIDIA");
        ngpus = 1;
    }
#elif defined(__linux__)
    os = "linux";
    siLinuxCpus(model, sizeof(model), &logical, &physical, types, &ntypes);
    struct sysinfo si;
    if (sysinfo(&si) == 0) mem_mb = (long long)((unsigned long long)si.totalram * si.mem_unit / (1024ull * 1024ull));
    ngpus = siLinuxGpus(gpus, SI_MAX_GPUS);
    nnodes = siLinuxNuma(nodes, SI_MAX_NODES);
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    logical = physical = n > 0 ? (int)n : 1;
#endif

    if (logical <= 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        logical = n > 0 ? (int)n : 1;
    }
    if (physical <= 0) physical = logical;

    /* No NUMA (every Apple system, most PCs): one node with every CPU and all the memory,
     * where every GPU is attached. */
    if (nnodes == 0) {
        nnodes = 1;
        snprintf(nodes[0].cpus, sizeof(nodes[0].cpus), logical > 1 ? "0-%d" : "0", logical - 1);
        nodes[0].mem_mb = mem_mb;
    }
    for (int i = 0; i < ngpus; i++) {
        if (gpus[i].numa == -2) gpus[i].numa = -1;   /* its card was seen, and gave no node */
        if (nnodes == 1 && gpus[i].numa < 0) gpus[i].numa = 0;
        /* A GPU on the system's memory can use as much of it as the system has. */
        if (gpus[i].unified && gpus[i].mem_mb == 0) gpus[i].mem_mb = mem_mb;
    }

    /* Efficiency cores are the kinds the system calls that (Apple), Intel's E-cores, and on
     * Arm every kind slower than the fastest. All other cores are performance cores, so a
     * machine with one kind has only those. */
    int perf = 0, eff = 0;
    for (int t = 0; t < ntypes; t++) {
        if (types[t].efficiency) eff += types[t].cores;
        else perf += types[t].cores;
    }
    if (ntypes == 0) perf = physical;

    const char *arch =
#if defined(__aarch64__) || defined(__arm64__)
        "arm64";
#elif defined(__x86_64__)
        "x86_64";
#elif defined(__arm__)
        "arm";
#elif defined(__i386__)
        "x86";
#else
        "unknown";
#endif

    SiText t = {0};
    siAppend(&t, "os=%s\n", os);
    siAppend(&t, "arch=%s\n", arch);
    if (model[0]) siAppend(&t, "cpu.model=%s\n", model);
    siAppend(&t, "cpu.logical=%d\n", logical);
    siAppend(&t, "cpu.physical=%d\n", physical);
    siAppend(&t, "cpu.performance=%d\n", perf);
    siAppend(&t, "cpu.efficiency=%d\n", eff);
    siAppend(&t, "cpu.types=%d\n", ntypes);
    for (int i = 0; i < ntypes; i++) {
        siAppend(&t, "cpu.type.%d.name=%s\n", i, types[i].name);
        siAppend(&t, "cpu.type.%d.class=%s\n", i, types[i].efficiency ? "efficiency" : "performance");
        siAppend(&t, "cpu.type.%d.cores=%d\n", i, types[i].cores);
        siAppend(&t, "cpu.type.%d.threads=%d\n", i, types[i].threads);
        siAppend(&t, "cpu.type.%d.mhz=%d\n", i, types[i].mhz);
    }
    siAppend(&t, "memory.mb=%lld\n", mem_mb);
    /* memory.available.mb changes while the program runs: it is read at each call and goes
     * here, between the two halves of the text. */
    gSiSplit = t.len;
    siAppend(&t, "numa.nodes=%d\n", nnodes);
    for (int i = 0; i < nnodes; i++) {
        siAppend(&t, "numa.%d.cpus=%s\n", i, nodes[i].cpus);
        siAppend(&t, "numa.%d.memory.mb=%lld\n", i, nodes[i].mem_mb);
    }
    siAppend(&t, "gpu.count=%d\n", ngpus);
    for (int i = 0; i < ngpus; i++) {
        if (gpus[i].name[0]) siAppend(&t, "gpu.%d.name=%s\n", i, gpus[i].name);
        if (gpus[i].vendor[0]) siAppend(&t, "gpu.%d.vendor=%s\n", i, gpus[i].vendor);
        siAppend(&t, "gpu.%d.cores=%d\n", i, gpus[i].cores);
        siAppend(&t, "gpu.%d.memory.mb=%lld\n", i, gpus[i].mem_mb);
        siAppend(&t, "gpu.%d.shared.mb=%lld\n", i, gpus[i].shared_mb);
        siAppend(&t, "gpu.%d.unified=%d\n", i, gpus[i].unified ? 1 : 0);
        siAppend(&t, "gpu.%d.numa=%d\n", i, gpus[i].numa);
    }
    /* Lines between facts, none after the last: a shell prints a value with its own line
     * break, and a program prints it with writeln. */
    if (t.buf && t.len > 0 && t.buf[t.len - 1] == '\n') t.buf[--t.len] = '\0';
    gSiText = t.buf ? t.buf : strdup("");
    if (gSiSplit > strlen(gSiText)) gSiSplit = strlen(gSiText);
}

static Value vmBuiltinSystemInfo(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count > 1) {
        runtimeError(vm, "SystemInfo expects no argument or one key.");
        return makeString("");
    }
    pthread_once(&gSiOnce, siBuild);
    const char *stored = gSiText ? gSiText : "";
    char live[64];
    snprintf(live, sizeof(live), "memory.available.mb=%lld\n", siAvailableMb());
    size_t head = gSiSplit, total = strlen(stored) + strlen(live);
    char *text = malloc(total + 1);
    if (!text) return makeString("");
    memcpy(text, stored, head);
    strcpy(text + head, live);
    strcpy(text + head + strlen(live), stored + head);
    if (arg_count == 0) {
        Value v = makeString(text);
        free(text);
        return v;
    }

    pscalCharArgToString(&args[0]);
    if (!isPascalStringType(VALUE_TYPE(args[0])) || !AS_STRING(args[0])) {
        free(text);
        runtimeError(vm, "SystemInfo's key must be a string.");
        return makeString("");
    }
    const char *key = AS_STRING(args[0]);
    size_t klen = strlen(key);
    Value result = makeString("");
    for (const char *line = text; *line;) {
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        if (len > klen && line[klen] == '=' && strncmp(line, key, klen) == 0) {
            result = makeStringLen(line + klen + 1, len - klen - 1);
            break;
        }
        if (!eol) break;
        line = eol + 1;
    }
    free(text);
    return result;
}

void registerSystemInfoBuiltin(void) {
    registerVmBuiltin("systeminfo", vmBuiltinSystemInfo,
                      BUILTIN_TYPE_FUNCTION, "SystemInfo", FX_PROC);
}
