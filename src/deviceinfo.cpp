#include "VSVulkan4.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <unknwn.h>
#include <tlhelp32.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <dlfcn.h>
#include <fstream>
#include <link.h>
#include <set>
#include <unistd.h>
#endif

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#define DEVICEINFO_X86
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

#ifdef _WIN32
// These interfaces need external linkage: their implementations live in
// dxcore.dll, so the compiler must allow subclasses outside this file.
namespace deviceinfo_dxcore {
// MinGW lacks dxcore_interface.h. Keep the COM methods in SDK order up
// through GetAdapterByLuid and QueryState, including the unused entries.
struct DxFactory : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateAdapterList(UINT, const GUID *, REFIID, void **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAdapterByLuid(const LUID &, REFIID, void **) = 0;
};

struct DxAdapter : IUnknown {
    virtual bool STDMETHODCALLTYPE IsValid() = 0;
    virtual bool STDMETHODCALLTYPE IsAttributeSupported(REFGUID) = 0;
    virtual bool STDMETHODCALLTYPE IsPropertySupported(UINT) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProperty(UINT, size_t, void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertySize(UINT, size_t *) = 0;
    virtual bool STDMETHODCALLTYPE IsQueryStateSupported(UINT) = 0;
    virtual HRESULT STDMETHODCALLTYPE QueryState(UINT, size_t, const void *, size_t, void *) = 0;
};
}
#endif

namespace {

constexpr char unknownValue[] = "unknown";

struct Report {
    VSMap *out;
    const VSAPI *api;

    void set(const char *key, const std::string &value) const {
        api->mapSetData(out, key, value.c_str(), static_cast<int>(value.size()), dtUtf8, maReplace);
    }
    void set(const char *key, int64_t value) const {
        api->mapSetInt(out, key, value, maReplace);
    }
    template<size_t N>
    void set(const char *key, const std::array<int64_t, N> &value) const {
        api->mapSetIntArray(out, key, value.data(), static_cast<int>(N));
    }
};

// CPU identification and VapourSynth optimization levels

struct CpuInfo {
    std::string name, vendor;
    int level = 0; // Outside the x86 plugin hierarchy.
    int64_t physical = 0, logical = 0;
    int64_t total = 0, available = -1;
};

std::string trim(const std::string &text) {
    auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

#ifdef DEVICEINFO_X86
struct Registers { uint32_t a, b, c, d; };

Registers cpuid(uint32_t leaf) {
#ifdef _MSC_VER
    int regs[4];
    __cpuidex(regs, static_cast<int>(leaf), 0);
    Registers r;
    std::memcpy(&r, regs, sizeof(r));
#else
    Registers r;
    __cpuid_count(leaf, 0, r.a, r.b, r.c, r.d);
#endif
    return r;
}

uint32_t xcr0() {
#ifdef _MSC_VER
    return static_cast<uint32_t>(_xgetbv(0));
#else
    uint32_t low, high;
    __asm__("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return low;
#endif
}

constexpr bool has(uint32_t value, uint32_t mask) {
    return (value & mask) == mask;
}

// Match doGetX86ABILevel in VapourSynth R82. The plugin loader checks more
// than the AVX2 and AVX512F bits, including the OS register save mask.
int pluginLevel(uint32_t leaf1c, Registers leaf7, uint32_t state) {
    // CMPXCHG16B, POPCNT, F16C, FMA3, MOVBE, AVX2 and BMI2.
    if (!has(leaf1c, (1u<<13) | (1u<<23) | (1u<<29) | (1u<<12) | (1u<<22)) ||
        !has(leaf7.b, (1u<<5) | (1u<<8)) || !has(state, 0x06))
        return 1; // Baseline
    // AVX512F, CD, BW, DQ and VL.
    if (!has(leaf7.b, (1u<<16) | (1u<<28) | (1u<<30) | (1u<<17) | (1u<<31)) || !has(state, 0xe0))
        return 2; // AVX2
    // IFMA, VAES, VBMI, VBMI2, VNNI, BITALG, VPOPCNTDQ and GFNI.
    if (!has(leaf7.b, 1u<<21) ||
        !has(leaf7.c, (1u<<9) | (1u<<1) | (1u<<6) | (1u<<11) | (1u<<12) | (1u<<14) | (1u<<8)))
        return 3; // AVX-512
    return 4; // ZN4
}

void x86Info(CpuInfo &info) {
    const auto base = cpuid(0);
    const uint32_t id[] = {base.b, base.d, base.c};
    info.vendor.assign(reinterpret_cast<const char *>(id), 12);
    if (info.vendor == "GenuineIntel") info.vendor = "Intel";
    if (info.vendor == "AuthenticAMD") info.vendor = "AMD";
    if (cpuid(0x80000000).a >= 0x80000004) {
        char brand[49]{};
        for (unsigned i = 0; i < 3; ++i) {
            const auto part = cpuid(0x80000002 + i);
            std::memcpy(brand + 16 * i, &part, 16);
        }
        info.name = trim(brand);
    }
    const auto flags = cpuid(1).c;
    if (base.a >= 7 && has(flags, (1u<<27) | (1u<<28))) // OSXSAVE and AVX
        info.level = pluginLevel(flags, cpuid(7), xcr0());
    else
        info.level = 1;
}
#endif

// CPU topology and system memory

#if defined(_WIN32)
void systemInfo(CpuInfo &info) {
    info.logical = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    DWORD size = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &size);
    std::vector<unsigned char> data(size);
    if (size && GetLogicalProcessorInformationEx(RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.data()), &size)) {
        for (DWORD i = 0; i < size;) {
            auto *entry = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.data() + i);
            if (!entry->Size) break;
            ++info.physical;
            i += entry->Size;
        }
    }
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        info.total = mem.ullTotalPhys;
        info.available = mem.ullAvailPhys;
    }
#ifndef DEVICEINFO_X86
    auto cpuString = [](const char *key) -> std::string {
        char text[256]{};
        DWORD bytes = sizeof(text);
        if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                         key, RRF_RT_REG_SZ, nullptr, text, &bytes) == ERROR_SUCCESS)
            return trim(text);
        return {};
    };
    info.name = cpuString("ProcessorNameString");
    info.vendor = cpuString("VendorIdentifier");
#endif
}
#elif defined(__APPLE__)
void systemInfo(CpuInfo &info) {
    auto read = [](const char *key, auto &value) {
        size_t bytes = sizeof(value);
        return sysctlbyname(key, &value, &bytes, nullptr, 0) == 0;
    };
    int physical = 0, logical = 0;
    if (read("hw.physicalcpu", physical)) info.physical = physical;
    if (read("hw.logicalcpu", logical)) info.logical = logical;
    read("hw.memsize", info.total);
    char brand[256]{};
    if (read("machdep.cpu.brand_string", brand)) info.name = trim(brand);
#ifdef __aarch64__
    info.vendor = "Apple";
#endif
    const auto host = mach_host_self();
    vm_statistics64_data_t stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_size_t page = 0;
    if (host_page_size(host, &page) == KERN_SUCCESS &&
        host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&stats), &count) == KERN_SUCCESS)
        info.available = (int64_t(stats.free_count) + stats.inactive_count) * page;
    mach_port_deallocate(mach_task_self(), host);
}
#elif defined(__linux__)
void systemInfo(CpuInfo &info) {
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online > 0) info.logical = online;
    std::ifstream mem("/proc/meminfo");
    std::string key, value;
    int64_t kb;
    while (mem >> key >> kb) {
        if (key == "MemTotal:") info.total = kb * 1024;
        if (key == "MemAvailable:") info.available = kb * 1024;
        std::getline(mem, value);
    }

    // Sibling lists identify cores across sockets, including asymmetric SMT.
    std::ifstream cpu("/proc/cpuinfo");
    std::set<std::string> cores;
    int64_t seen = 0;
    while (std::getline(cpu, value)) {
        const auto sep = value.find(':');
        if (sep == std::string::npos) continue;
        key = trim(value.substr(0, sep));
        value = trim(value.substr(sep + 1));
        if (key == "processor") {
            std::ifstream siblings("/sys/devices/system/cpu/cpu" + value + "/topology/thread_siblings_list");
            std::string list;
            if (siblings >> list) {
                cores.insert(list);
                ++seen;
            }
        } else if (info.name.empty() && (key == "model name" || key == "Hardware")) {
            info.name = value;
        } else if (info.vendor.empty() && key == "CPU implementer") {
            if (value == "0x41") info.vendor = "Arm";
            else if (value == "0x51") info.vendor = "Qualcomm";
            else if (value == "0x61") info.vendor = "Apple";
            else if (value == "0x4e") info.vendor = "NVIDIA";
            else info.vendor = value;
        }
    }
    if (seen == info.logical) info.physical = static_cast<int64_t>(cores.size());
    if (info.name.empty()) {
        std::ifstream soc("/sys/devices/soc0/machine");
        std::getline(soc, info.name);
    }
}
#endif

void cpu(Report report, VSCore *) {
    CpuInfo info;
#if defined(__x86_64__) || defined(_M_X64)
    const char *arch = "x86_64";
#elif defined(__i386__) || defined(_M_IX86)
    const char *arch = "x86";
#elif defined(__aarch64__) || defined(_M_ARM64)
    const char *arch = "arm64";
#elif defined(__arm__) || defined(_M_ARM)
    const char *arch = "arm";
#else
    const char *arch = unknownValue;
#endif
#ifdef DEVICEINFO_X86
    x86Info(info);
#endif
    systemInfo(info);
    report.set("name", info.name);
    report.set("vendor", info.vendor.empty() ? unknownValue : info.vendor);
    report.set("cores_logical", info.logical);
    report.set("cores_physical", info.physical);
    report.set("architecture", arch);
    report.set("optimization_level", info.level);
    report.set("ram_total", info.total);
    report.set("ram_free", info.available);
}

// Matching the Vulkan device to CUDA and HIP

struct ComputeInfo {
    int cudaIndex = -1;
    std::array<int64_t, 2> cudaVersion{};
    std::array<int64_t, 2> computeCapability{};
    int hipIndex = -1;
    std::array<int64_t, 3> hipVersion{};
    std::array<int64_t, 3> gfx{};
};

struct DeviceId {
    const uint8_t *uuid;
    const uint8_t *luid;
    std::string pciAddress;
};

std::string pciAddress(uint32_t domain, uint32_t bus, uint32_t device, uint32_t function) {
    char address[32];
    std::snprintf(address, sizeof(address), "%04x:%02x:%02x.%x", domain, bus, device, function);
    return address;
}

#if defined(_WIN32) || defined(__linux__)
// Load libraries on demand. Keep the module resident across
// queries so unloading cannot tear down driver state used by other plugins.
namespace fs = std::filesystem;

class Library {
#ifdef _WIN32
    HMODULE handle = nullptr;
#else
    void *handle = nullptr;
#endif
public:
    Library() = default;
    explicit Library(const fs::path &path, bool loadedOnly = false) {
#ifdef _WIN32
        if (loadedOnly)
            GetModuleHandleExW(0, path.c_str(), &handle);
        else
            handle = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS);
#else
        handle = dlopen(path.c_str(), RTLD_LOCAL | RTLD_NOW | (loadedOnly ? RTLD_NOLOAD : 0));
#endif
    }

    void discard() {
        if (!handle) return;
#ifdef _WIN32
        FreeLibrary(handle);
#else
        dlclose(handle);
#endif
        handle = nullptr;
    }

    template<class Fn>
    Fn symbol(const char *name) const {
#ifdef _WIN32
        auto address = handle ? GetProcAddress(handle, name) : nullptr;
#else
        auto address = handle ? dlsym(handle, name) : nullptr;
#endif
        Fn fn;
        static_assert(sizeof(fn) == sizeof(address));
        std::memcpy(&fn, &address, sizeof(fn));
        return fn;
    }

    template<class... Args>
    auto function(const char *name) const {
        return symbol<int (VS_CC *)(Args...)>(name);
    }
};

struct Uuid { uint8_t bytes[16]; };

bool matchesUuid(const DeviceId &id, const Uuid &uuid) {
    return std::any_of(uuid.bytes, uuid.bytes + 16, [](uint8_t b) { return b != 0; }) &&
           std::memcmp(uuid.bytes, id.uuid, 16) == 0;
}

// CUDA

ComputeInfo cudaInfo(const DeviceId &id) {
#ifdef _WIN32
    static const Library lib{"nvcuda.dll"};
#else
    static const Library lib{"libcuda.so.1"};
#endif
    const auto init = lib.function<unsigned>("cuInit");
    const auto getCount = lib.function<int *>("cuDeviceGetCount");
    const auto getDevice = lib.function<int *, int>("cuDeviceGet");
    auto getUuid = lib.function<Uuid *, int>("cuDeviceGetUuid_v2");
    if (!getUuid) getUuid = lib.function<Uuid *, int>("cuDeviceGetUuid");
    const auto version = lib.function<int *>("cuDriverGetVersion");
    const auto attribute = lib.function<int *, int, int>("cuDeviceGetAttribute");
    int count = 0;
    if (!init || !getCount || !getDevice || !getUuid || init(0) || getCount(&count)) return {};

    for (int i = 0; i < count; ++i) {
        int device;
        Uuid uuid{};
        if (getDevice(&device, i) || getUuid(&uuid, device) || !matchesUuid(id, uuid)) continue;
        ComputeInfo result;
        result.cudaIndex = i;
        int v, major, minor;
        if (version && !version(&v)) result.cudaVersion = {v / 1000, v / 10 % 100};
        // CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR / MINOR from cuda.h.
        if (attribute && !attribute(&major, 75, device) && !attribute(&minor, 76, device))
            result.computeCapability = {major, minor};
        return result;
    }
    return {};
}

// HIP

// 64-bit hipDeviceProp_tR0600 layout from hip/hip_runtime_api.h.
// Opaque storage covers the fields we do not read.
struct alignas(8) HipPropertiesR0600 {
    char name[256];
    Uuid uuid;
    uint8_t luid[8];
    uint8_t unused[880];
    char gcnArchName[256];
    uint8_t tail[56];
};
static_assert(offsetof(HipPropertiesR0600, gcnArchName) == 1160);
static_assert(sizeof(HipPropertiesR0600) == 1472);

// HIP 5's unversioned hipGetDeviceProperties uses the legacy layout
// (hipDeviceProp_tR0000 in hip/hip_deprecated.h). Reserve the same
// buffer size as the larger R0600 layout, but read only gcnArchName.
struct alignas(8) HipPropertiesR0000 {
    uint8_t unused[396];
    char gcnArchName[256];
    uint8_t tail[sizeof(HipPropertiesR0600) - 396 - 256];
};
static_assert(offsetof(HipPropertiesR0000, gcnArchName) == 396);

std::array<int64_t, 3> parseGfxArchitecture(std::string_view name) {
    // Stop at the end of the HIP string or a target feature suffix such as :xnack+.
    name = name.substr(0, name.find_first_of(":\0", 0, 2));
    if (name.size() < 6 || name.substr(0, 3) != "gfx") return {};

    // GFX uses a decimal major and minor, then a hexadecimal stepping (gfx90a = 9.0.10).
    const char *end = name.data() + name.size();
    unsigned major, stepping;
    const auto parsed = std::from_chars(name.data() + 3, end - 2, major);
    if (parsed.ec != std::errc{} || parsed.ptr != end - 2 || !major) return {};
    const int minor = end[-2] - '0';
    if (minor < 0 || minor > 9 || std::from_chars(end - 1, end, stepping, 16).ec != std::errc{}) return {};
    return {major, minor, stepping};
}

// Match only the HIP runtime itself. A bare library has an empty version
// and sorts after numbered releases (including multi-digit majors).
struct HipCandidate {
    fs::path path;
    std::vector<unsigned> version;
};
using HipCandidates = std::vector<HipCandidate>;

void addHipCandidate(HipCandidates &list, const fs::path &path) {
    auto file = path.filename().u8string();
#ifdef _WIN32
    for (char &c : file)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (file.size() < 4 || file.compare(file.size() - 4, 4, ".dll") != 0) return;
    file.resize(file.size() - 4);
    constexpr std::string_view base = "amdhip64";
    constexpr char separator = '_';
#else
    constexpr std::string_view base = "libamdhip64.so";
    constexpr char separator = '.';
#endif
    if (file.compare(0, base.size(), base) != 0) return;
    std::vector<unsigned> version;
    size_t i = base.size();
    while (i < file.size()) {
        if (file[i++] != separator || i == file.size()) return;
        unsigned value = 0;
        const auto parsed = std::from_chars(file.data() + i, file.data() + file.size(), value);
        if (parsed.ec != std::errc{}) return;
        i = static_cast<size_t>(parsed.ptr - file.data());
        version.push_back(value);
#ifdef _WIN32
        if (i != file.size()) return;
#endif
    }
    list.push_back({path, std::move(version)});
}

HipCandidates loadedHipLibraries() {
    HipCandidates list;
#ifdef _WIN32
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snapshot != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W module{};
        module.dwSize = sizeof(module);
        if (Module32FirstW(snapshot, &module)) {
            do {
                if (_wcsnicmp(module.szModule, L"amdhip64", 8) == 0)
                    addHipCandidate(list, module.szExePath);
            } while (Module32NextW(snapshot, &module));
        }
        CloseHandle(snapshot);
    }
#else
    dl_iterate_phdr([](dl_phdr_info *module, size_t, void *data) {
        if (module->dlpi_name && std::strstr(module->dlpi_name, "libamdhip64.so"))
            addHipCandidate(*static_cast<HipCandidates *>(data), module->dlpi_name);
        return 0;
    }, &list);
#endif
    return list;
}

HipCandidates installedHipLibraries() {
    HipCandidates list;
#ifdef _WIN32
    wchar_t system[MAX_PATH];
    const auto length = GetSystemDirectoryW(system, MAX_PATH);
    if (length && length < MAX_PATH) {
        const fs::path dir(system);
        WIN32_FIND_DATAW entry{};
        const auto search = FindFirstFileW((dir / L"amdhip64*.dll").c_str(), &entry);
        if (search != INVALID_HANDLE_VALUE) {
            do {
                if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    addHipCandidate(list, dir / entry.cFileName);
            } while (FindNextFileW(search, &entry));
            FindClose(search);
        }
    }
    if (list.empty()) addHipCandidate(list, L"amdhip64.dll");
#else
    for (const char *dir : {"/opt/rocm/lib", "/opt/rocm/lib64", "/usr/local/lib", "/usr/lib64",
                            "/usr/lib", "/usr/lib/x86_64-linux-gnu", "/usr/lib/aarch64-linux-gnu"}) {
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().native().find("/libamdhip64.so") != std::string::npos)
                addHipCandidate(list, it->path());
        }
    }
    // Let the dynamic loader find installations outside these directories.
    addHipCandidate(list, "libamdhip64.so");
#endif
    return list;
}

Library findHipLibrary() {
    for (bool loadedOnly : {true, false}) {
        auto list = loadedOnly ? loadedHipLibraries() : installedHipLibraries();
        std::stable_sort(list.begin(), list.end(), [](const auto &a, const auto &b) {
            return a.version > b.version;
        });
        for (const auto &candidate : list) {
            Library lib(candidate.path, loadedOnly);
            const auto count = lib.function<int *>("hipGetDeviceCount");
            int devices = 0;
            if (count && ((sizeof(void *) == 8 && lib.function<HipPropertiesR0600 *, int>("hipGetDevicePropertiesR0600")) ||
                 lib.function<Uuid *, int>("hipDeviceGetUuid") ||
                 lib.function<char *, int, int>("hipDeviceGetPCIBusId")) && !count(&devices))
                return lib;
            lib.discard();
        }
    }
    return {};
}

ComputeInfo hipInfo(const DeviceId &id) {
    static const Library lib = findHipLibrary();
    const auto version = lib.function<int *>("hipRuntimeGetVersion");
    const auto getCount = lib.function<int *>("hipGetDeviceCount");
    const auto getProps = lib.function<HipPropertiesR0600 *, int>("hipGetDevicePropertiesR0600");
    const auto getUuid = lib.function<Uuid *, int>("hipDeviceGetUuid");
    const auto getBus = lib.function<char *, int, int>("hipDeviceGetPCIBusId");
    int count = 0;
    if (!getCount || getCount(&count)) return {};

    for (int i = 0; i < count; ++i) {
        HipPropertiesR0600 props{};
        const bool valid = sizeof(void *) == 8 && getProps && !getProps(&props, i);
        bool match = valid && (matchesUuid(id, props.uuid) ||
            (id.luid && std::memcmp(id.luid, props.luid, 8) == 0));
        Uuid uuid{};
        if (!match && getUuid && !getUuid(&uuid, i)) match = matchesUuid(id, uuid);
        char address[32]{};
        if (!match && getBus && !id.pciAddress.empty() && !getBus(address, sizeof(address), i))
            match = id.pciAddress == address;
        if (!match) continue;

        ComputeInfo result;
        result.hipIndex = i;
        int v;
        if (version && !version(&v)) result.hipVersion = {v / 10000000, v / 100000 % 100, v % 100000};
        if (valid) {
            result.gfx = parseGfxArchitecture({props.gcnArchName, sizeof(props.gcnArchName)});
        } else if (sizeof(void *) == 8 && result.hipVersion[0] == 5) {
            const auto getLegacy = lib.function<HipPropertiesR0000 *, int>("hipGetDeviceProperties");
            HipPropertiesR0000 legacy{};
            if (getLegacy && !getLegacy(&legacy, i))
                result.gfx = parseGfxArchitecture({legacy.gcnArchName, sizeof(legacy.gcnArchName)});
        }
        return result;
    }
    return {};
}

#ifdef __linux__
std::array<int64_t, 3> kfdGfxArchitecture(const DeviceId &id) {
    if (id.pciAddress.empty()) return {};
    // KFD node numbers are independent of Vulkan and HIP device indices.
    constexpr auto nodes = "/sys/class/kfd/kfd/topology/nodes";
    std::error_code ec;
    for (fs::directory_iterator it(nodes, ec), end; !ec && it != end; it.increment(ec)) {
        std::ifstream properties(it->path() / "properties");
        uint64_t domain = UINT64_MAX, location = UINT64_MAX, target = 0;
        std::string key;
        uint64_t value;
        while (properties >> key >> value) {
            if (key == "domain") domain = value;
            else if (key == "location_id") location = value;
            else if (key == "gfx_target_version") target = value;
        }
        if (domain > UINT32_MAX || location > UINT16_MAX || target < 10000 || target > UINT32_MAX) continue;
        const auto bdf = static_cast<uint32_t>(location);
        if (id.pciAddress != pciAddress(static_cast<uint32_t>(domain), bdf >> 8, (bdf >> 3) & 31, bdf & 7)) continue;
        // KFD encodes each component as two decimal digits, e.g. gfx90a = 90010.
        const auto version = static_cast<int64_t>(target);
        return {version / 10000, version / 100 % 100, version % 100};
    }
    return {};
}
#endif

ComputeInfo queryCompute(uint32_t vendor, const DeviceId &id) {
    if (vendor == 0x10de) return cudaInfo(id);
    if (vendor == 0x1002) {
        auto result = hipInfo(id);
#ifdef __linux__
        if (!result.gfx[0]) result.gfx = kfdGfxArchitecture(id);
#endif
        return result;
    }
    return {};
}
#else
ComputeInfo queryCompute(uint32_t, const DeviceId &) { return {}; }
#endif

// Vulkan device properties and capabilities

const char *vendorName(uint32_t id) {
    switch (id) {
    case 0x10de: return "NVIDIA";
    case 0x1002: return "AMD";
    case 0x8086: return "Intel";
    case 0x106b: return "Apple";
    case 0x5143: return "Qualcomm";
    case 0x13b5: return "Arm";
    case 0x1010: return "Imagination Technologies";
    case 0x14e4: return "Broadcom";
    case 0x144d: return "Samsung";
    case 0x1414: return "Microsoft";
    case 0x1ae0: return "Google";
    case 0x15ad: return "VMware";
    case VK_VENDOR_ID_KHRONOS: return "Khronos";
    case VK_VENDOR_ID_VIV: return "Vivante";
    case VK_VENDOR_ID_VSI: return "VeriSilicon";
    case VK_VENDOR_ID_KAZAN: return "Kazan";
    case VK_VENDOR_ID_CODEPLAY: return "Codeplay";
    case VK_VENDOR_ID_MESA: return "Mesa";
    case VK_VENDOR_ID_POCL: return "PoCL";
    case VK_VENDOR_ID_MOBILEYE: return "Mobileye";
    // Registered after the Vulkan 1.4.341 headers used by the build.
    case 0x10008: return "Ape";
    case 0x10009: return "Apex Compute";
    default: return unknownValue;
    }
}

const char *deviceType(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return "cpu";
    default: return "other";
    }
}

std::string uuidHex(const uint8_t *uuid) {
    constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (unsigned i = 0; i < VK_UUID_SIZE; ++i) {
        text += digits[uuid[i] >> 4];
        text += digits[uuid[i] & 15];
    }
    return text;
}

template<class T>
T structure(VkStructureType type, void *next = nullptr) {
    T value{};
    value.sType = type;
    value.pNext = next;
    return value;
}

struct VulkanError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::vector<VkExtensionProperties> deviceExtensions(VkPhysicalDevice device, PFN_vkEnumerateDeviceExtensionProperties query) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        uint32_t count = 0;
        if (query(device, nullptr, &count, nullptr) != VK_SUCCESS) break;
        if (!count) return {};
        std::vector<VkExtensionProperties> entries(count);
        const auto result = query(device, nullptr, &count, entries.data());
        if (result == VK_INCOMPLETE) continue;
        if (result != VK_SUCCESS) break;
        entries.resize(count);
        return entries;
    }
    throw VulkanError("DeviceInfo: Vulkan capability enumeration failed");
}

// Resolve against the core's own instance. Never cache entry points across
// cores or depend on the layout of VapourSynth's Vulkan function table.
struct VulkanQueries {
    PFN_vkEnumerateDeviceExtensionProperties enumerateExtensions;
    PFN_vkGetPhysicalDeviceProperties2 properties;
    PFN_vkGetPhysicalDeviceFeatures2 features;
};

template<class Fn>
Fn requiredQuery(const VSVulkanCoreHandles &handles, const char *name) {
    const auto fn = handles.getInstanceProcAddr(handles.instance, name);
    if (!fn) throw VulkanError(std::string("DeviceInfo: Vulkan query unavailable: ") + name);
    return reinterpret_cast<Fn>(fn);
}

VulkanQueries resolveQueries(const VSVulkanCoreHandles &handles) {
    if (!handles.getInstanceProcAddr || !handles.instance || !handles.physicalDevice)
        throw VulkanError("DeviceInfo: missing VapourSynth Vulkan handles");
    return {
        requiredQuery<PFN_vkEnumerateDeviceExtensionProperties>(handles, "vkEnumerateDeviceExtensionProperties"),
        requiredQuery<PFN_vkGetPhysicalDeviceProperties2>(handles, "vkGetPhysicalDeviceProperties2"),
        requiredQuery<PFN_vkGetPhysicalDeviceFeatures2>(handles, "vkGetPhysicalDeviceFeatures2")
    };
}

#ifdef _WIN32
int64_t windowsFreeVram(const uint8_t *luid) {
    using namespace deviceinfo_dxcore;
    if (!luid) return -1;
    static const Library lib{"dxcore.dll"};
    using CreateFactory = HRESULT (WINAPI *)(REFIID, void **);
    const auto create = lib.symbol<CreateFactory>("DXCoreCreateAdapterFactory");
    if (!create) return -1;

    constexpr GUID factoryId{0x78ee5945, 0xc36e, 0x4b13, {0xa6, 0x69, 0x00, 0x5d, 0xd1, 0x1c, 0x0f, 0x06}};
    constexpr GUID adapterId{0xf0db4c7f, 0xfe5a, 0x42a2, {0xbd, 0x62, 0xf2, 0xa6, 0xcf, 0x6f, 0xc8, 0x3e}};
    void *factoryPtr = nullptr, *adapterPtr = nullptr;
    if (FAILED(create(factoryId, &factoryPtr))) return -1;
    auto *factory = static_cast<DxFactory *>(factoryPtr);
    LUID key;
    std::memcpy(&key, luid, sizeof(key));
    const auto status = factory->GetAdapterByLuid(key, adapterId, &adapterPtr);
    factory->Release();
    if (FAILED(status)) return -1;
    auto *adapter = static_cast<DxAdapter *>(adapterPtr);

    constexpr UINT dedicatedAdapterMemory = 7, physicalAdapterCount = 15;
    constexpr UINT adapterMemoryUsageBytes = 2;
    // A linked group can have multiple physical GPUs under one LUID.
    // Avoid mixing a group-wide capacity with one physical GPU's usage.
    UINT count = 0;
    uint64_t total = 0;
    struct { UINT physicalAdapterIndex, memoryType; } input{0, 0}; // Dedicated
    struct { uint64_t committed, resident; } usage{};
    const bool ok = adapter->IsQueryStateSupported(adapterMemoryUsageBytes) &&
        SUCCEEDED(adapter->GetProperty(physicalAdapterCount, sizeof(count), &count)) && count == 1 &&
        SUCCEEDED(adapter->GetProperty(dedicatedAdapterMemory, sizeof(total), &total)) &&
        SUCCEEDED(adapter->QueryState(adapterMemoryUsageBytes, sizeof(input), &input, sizeof(usage), &usage));
    adapter->Release();
    if (!ok || !total || total > INT64_MAX || usage.resident > total) return -1;
    return static_cast<int64_t>(total - usage.resident);
}
#elif defined(__linux__)
int64_t nvidiaFreeVram(const std::string &uuid) {
    static const Library lib{"libnvidia-ml.so.1"};
    struct Memory { uint64_t total, free, used; }; // nvmlMemory_t (v1)
    const auto init = lib.function<>("nvmlInit_v2");
    const auto shutdown = lib.function<>("nvmlShutdown");
    const auto byUuid = lib.function<const char *, void **>("nvmlDeviceGetHandleByUUID");
    const auto getMemory = lib.function<void *, Memory *>("nvmlDeviceGetMemoryInfo");
    if (!init || !shutdown || !byUuid || !getMemory) return -1;

    // NVML indices can differ from both CUDA and Vulkan enumeration order.
    const auto key = "GPU-" + uuid.substr(0, 8) + "-" + uuid.substr(8, 4) + "-" +
                     uuid.substr(12, 4) + "-" + uuid.substr(16, 4) + "-" + uuid.substr(20);
    if (init()) return -1;
    void *device = nullptr;
    Memory memory{};
    const bool ok = !byUuid(key.c_str(), &device) && !getMemory(device, &memory);
    shutdown();
    if (!ok || !memory.total || memory.free > memory.total || memory.free > INT64_MAX) return -1;
    return static_cast<int64_t>(memory.free);
}

int64_t amdFreeVram(const std::string &address) {
    if (address.empty()) return -1;
    const auto dir = fs::path("/sys/bus/pci/devices") / address;
    int64_t total, used;
    if (!(std::ifstream(dir / "mem_info_vram_total") >> total) ||
        !(std::ifstream(dir / "mem_info_vram_used") >> used) ||
        total <= 0 || used < 0 || used > total) return -1;
    return total - used;
}
#endif

struct GpuInfo {
    std::string name, uuid, driverVersion;
    const char *vendor = unknownValue;
    VkPhysicalDeviceType type = VK_PHYSICAL_DEVICE_TYPE_OTHER;
    int64_t vramTotal = 0, vramFree = -1;
    bool unified = false, shaderFloat16 = false;
    ComputeInfo compute;
};

GpuInfo queryGpu(const VSVULKANAPI *api, VSCore *core) {
    // Explicit auto-selection avoids R82's device creation warning. An existing
    // selection also rejects this call, so let getVulkanCoreInfo report the outcome.
    api->setVulkanDevice(core, -1, nullptr, 0);

    char error[512]{};
    VSVulkanCoreInfo info{};
    VSVulkanCoreHandles handles{};
    if (api->getVulkanCoreInfo(core, &info, error, sizeof(error)) ||
        api->getVulkanHandles(core, &handles, error, sizeof(error)))
        throw VulkanError(error[0] ? error : "DeviceInfo: could not access the VapourSynth Vulkan device");
    const auto vk = resolveQueries(handles);

    const auto device = handles.physicalDevice;
    const auto extensions = deviceExtensions(device, vk.enumerateExtensions);
    auto supports = [&](const char *name) {
        return std::any_of(extensions.begin(), extensions.end(), [&](const auto &ext) {
            return std::strcmp(ext.extensionName, name) == 0;
        });
    };

    auto pci = structure<VkPhysicalDevicePCIBusInfoPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT);
    auto driver = structure<VkPhysicalDeviceDriverProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
        supports(VK_EXT_PCI_BUS_INFO_EXTENSION_NAME) ? &pci : nullptr);
    auto props = structure<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver);
    vk.properties(device, &props);
    const auto &p = props.properties;

    auto f12 = structure<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    auto features = structure<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12);
    vk.features(device, &features);

    DeviceId id{info.deviceUUID, info.deviceLUIDValid ? info.deviceLUID : nullptr, {}};
    if (driver.pNext)
        id.pciAddress = pciAddress(pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
    GpuInfo result;
    result.name = info.deviceName;
    result.vendor = vendorName(p.vendorID);
    result.uuid = uuidHex(info.deviceUUID);
    result.type = p.deviceType;
    result.driverVersion = driver.driverInfo;
    result.compute = queryCompute(p.vendorID, id);
    result.vramTotal = info.deviceMemory;
    result.unified = info.unifiedMemory != 0;
    if (result.type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
#ifdef _WIN32
        result.vramFree = windowsFreeVram(id.luid);
#elif defined(__linux__)
        if (p.vendorID == 0x10de) result.vramFree = nvidiaFreeVram(result.uuid);
        if (p.vendorID == 0x1002) result.vramFree = amdFreeVram(id.pciAddress);
#endif
    }
    result.shaderFloat16 = f12.shaderFloat16 != 0;
    return result;
}

void gpu(Report report, VSCore *core) {
    // Keep the entire default report if Vulkan fails partway through the query.
    GpuInfo info;
    std::string error;
    try {
        info = queryGpu(report.api->getVulkanAPI(), core);
    } catch (const VulkanError &e) {
        error = e.what();
    }

    report.set("available", error.empty());
    report.set("error", error);
    report.set("name", info.name);
    report.set("vendor", info.vendor);
    report.set("uuid", info.uuid);
    report.set("type", deviceType(info.type));
    report.set("driver_version", info.driverVersion);
    report.set("vram_total", info.vramTotal);
    report.set("vram_free", info.vramFree);
    report.set("unified_memory", info.unified);
    report.set("shader_float16", info.shaderFloat16);
    const auto &compute = info.compute;
    report.set("cuda_index", compute.cudaIndex);
    report.set("cuda_version", compute.cudaVersion);
    report.set("cuda_compute_capability", compute.computeCapability);
    report.set("hip_index", compute.hipIndex);
    report.set("hip_version", compute.hipVersion);
    report.set("hip_gfx_architecture", compute.gfx);
}

// VapourSynth entry points

template<void (*query)(Report, VSCore *)>
void VS_CC run(const VSMap *, VSMap *out, void *, VSCore *core, const VSAPI *api) {
    try {
        query({out, api}, core);
    } catch (const std::exception &error) {
        api->mapSetError(out, error.what());
    } catch (...) {
        api->mapSetError(out, "DeviceInfo: device query failed");
    }
}
} // namespace

VS_EXTERNAL_API(void) VapourSynthPluginInit2(VSPlugin *plugin, const VSPLUGINAPI *api) {
    api->configPlugin("com.pifroggi.deviceinfo", "deviceinfo", "DeviceInfo",
                      VS_MAKE_VERSION(DEVICEINFO_MAJOR, DEVICEINFO_MINOR), VAPOURSYNTH_API_VERSION, 0, plugin);
    api->registerFunction("CPU", "",
        "name:data;vendor:data;cores_logical:int;cores_physical:int;architecture:data;"
        "optimization_level:int;ram_total:int;ram_free:int;",
        run<cpu>, nullptr, plugin);
    api->registerFunction("GPU", "",
        "available:int;error:data;"
        "name:data;vendor:data;uuid:data;type:data;driver_version:data;"
        "vram_total:int;vram_free:int;unified_memory:int;"
        "shader_float16:int;"
        "cuda_index:int;cuda_version:int[];cuda_compute_capability:int[];"
        "hip_index:int;hip_version:int[];hip_gfx_architecture:int[];",
        run<gpu>, nullptr, plugin);
}
