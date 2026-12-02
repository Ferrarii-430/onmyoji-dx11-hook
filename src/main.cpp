#include <atomic>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <wincodec.h>
#include <cmath>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <string>
#include <vector>

// ============================================================================
// 共享内存协议：DLL 把最新一帧的原始像素(BGRA, top-down, 紧密排列)写入命名
// file mapping，script 进程可直接映射读取，无需 PNG 落盘/解码中转。
// 该结构体布局必须与 script 侧 (Dx11CaptureShared.h) 保持完全一致。
// ============================================================================

// 命名对象名 = 固定前缀 + "_" + 当前进程 PID。
// 多开时每个游戏进程各注入一份 DLL，若共用固定名会互相覆写像素数据，
// 表现为「A 窗口的截图里出现 B 窗口的画面」。规则必须与脚本侧
// src/game/GameContext.h 完全一致，否则会注入成功但永远截不到图。
static std::wstring MakePidScopedName(const wchar_t* prefix) {
    return std::wstring(prefix) + L"_" + std::to_wstring(GetCurrentProcessId());
}

// 函数内 static：保证在 DLL 被加载后才求值，此时 GetCurrentProcessId() 有效
static const std::wstring& CaptureSharedName() {
    static const std::wstring name = MakePidScopedName(L"OnmyojiDx11CaptureShared");
    return name;
}

static const uint32_t kDx11SharedMagic = 0x31315844; // 'DX11'
static const uint32_t kDx11SharedVersion = 1;
// 支持的最大分辨率（用于预留共享内存大小），4K 足够覆盖桌面版窗口。
static const uint32_t kDx11SharedMaxW = 3840;
static const uint32_t kDx11SharedMaxH = 2160;

#pragma pack(push, 4)
struct Dx11CaptureShared {
    uint32_t magic;     // kDx11SharedMagic
    uint32_t version;   // kDx11SharedVersion
    uint32_t sequence;  // 每次成功写入自增（读端可用于判断是否有新帧）
    uint32_t status;    // 0 = 成功，非 0 = 无有效数据
    uint32_t width;
    uint32_t height;
    uint32_t channels;  // 固定为 4 (BGRA)
    uint32_t dataSize;  // = width * height * 4
    // 紧随其后是像素数据（BGRA, top-down, 每行 width*4 字节，无 padding）
};
#pragma pack(pop)

// ============================================================================
// 坐标点击/滑动（后台输入注入）共享内存协议。
// DLL 已注入游戏进程内部，可直接拿到 swap chain 的输出窗口(HWND)，向其
// PostMessage(WM_MOUSEMOVE/WM_LBUTTONDOWN/WM_LBUTTONUP)。相比外部进程的
// SendInput/PostMessage，本方式不依赖前台焦点、坐标为客户区坐标、且与 Unity
// 输入主线程同进程投递，适合 Unity 游戏后台运行时的坐标点击/滑动。
// 触发方式：
//   1) 快速路径：script 进程把命令写入 OnmyojiDx11ClickShared 共享内存，
//      再 SetEvent(OnmyojiDx11ClickRequest)。DLL 点击工作线程被唤醒执行。
//   2) 回退路径：injector -click/-swipe 经 CreateRemoteThread 调用导出
//      InjectClick/InjectSwipe，内部同样写共享内存 + SetEvent，
//      由同一工作线程执行，保证时序一致。
// 该结构体布局必须与 script 侧 (Dx11CaptureShared.h::Dx11ClickCommand) 一致。
// ============================================================================
static const std::wstring& ClickSharedName() {
    static const std::wstring name = MakePidScopedName(L"OnmyojiDx11ClickShared");
    return name;
}
static const std::wstring& ClickRequestEventName() {
    static const std::wstring name = MakePidScopedName(L"OnmyojiDx11ClickRequest");
    return name;
}
static const uint32_t kClickMagic   = 0x314B4C43; // 'CLK1'
static const uint32_t kClickVersion = 2;

// 滑动轨迹类型常量，取值与 script 侧 Dx11CaptureShared.h 保持一致
static const uint32_t kSwipeTrajectoryLinear     = 0;
static const uint32_t kSwipeTrajectoryBezier     = 1;
static const uint32_t kSwipeTrajectorySCurve     = 2;
static const uint32_t kSwipeTrajectoryRandomWalk = 3;

#pragma pack(push, 4)
struct Dx11ClickCommand {
    uint32_t magic;     // kClickMagic
    uint32_t version;   // kClickVersion
    uint32_t sequence;  // 写端每次请求自增
    uint32_t doneSeq;   // DLL 执行投递后置为本次 sequence
    int32_t  x;         // 起点，截图像素坐标（与后备缓冲区一致）
    int32_t  y;
    // ---- v2 新增：滑动扩展字段（单击时 x2==x && y2==y）----
    int32_t  x2;        // 滑动终点（抬起点）；单击时与 x/y 相同
    int32_t  y2;
    uint32_t trajectory; // 滑动轨迹类型；单击时忽略
    uint32_t durationMs; // 按下到抬起的总时长；0 视为单击
};
#pragma pack(pop)

#include "MinHook.h"

using Microsoft::WRL::ComPtr;

typedef HRESULT(STDMETHODCALLTYPE* Present_t)(IDXGISwapChain*, UINT, UINT);
static Present_t g_originalPresent = nullptr;
static std::atomic<IDXGISwapChain*> g_swap{ nullptr };
static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static std::atomic<bool> g_initialized{ false };
static CRITICAL_SECTION g_logCs;
static std::wstring g_logPath;          // empty => 使用临时目录
static bool g_logInited = false;
static HANDLE g_hookThread = nullptr;
static std::atomic<bool> g_hookStopped{false};
static std::atomic<bool> g_cleanupInProgress{false};
static HMODULE g_hModule = nullptr;
static bool g_selfUnloading = false;

// 保护对 D3D11 immediate context / device 的访问。
// ID3D11DeviceContext 的 immediate context 不是线程安全的，游戏渲染线程会持续
// 在该 context 上渲染，因此绝不能在其它线程直接使用它。
static CRITICAL_SECTION g_deviceCs;
static bool g_deviceCsInited = false;

// === 安全卸载支撑 ===
// 正在 hkPresent 内执行的线程数（覆盖从进入钩子到调用原始 Present 返回的
// 全程）。StopHookAndCleanup 禁用钩子后等待其归零，确保渲染线程已离开
// DLL 代码（含 MinHook trampoline）再执行卸载。
static std::atomic<int> g_inHookCount{ 0 };
// 正在导出 API（CaptureFrame/InjectClick/SetLogPath）内执行的外部线程数。
// 卸载前同样等待归零，避免远程调用线程仍在执行 DLL 代码时 unmap。
static std::atomic<int> g_apiCallCount{ 0 };
// 日志停机标志：置位后 Log() 直接返回。修复原实现“DeleteCriticalSection
// 之后仍调用 Log（含 DLL_PROCESS_DETACH 中的调用）”的未定义行为。
static std::atomic<bool> g_logShutdown{ false };

// 截图请求：CaptureFrame 在远程线程被调用，但真正的 D3D 操作必须放到渲染线程
// (hkPresent) 中执行，否则跨线程使用 immediate context 会损坏 GPU 命令流，
// 概率性导致显卡驱动崩溃/TDR 失败，从而出现全屏花屏、需要重启的严重问题。
static std::atomic<bool> g_captureRequested{ false };
static std::wstring g_capturePath;      // 受 g_deviceCs 保护
static std::atomic<bool> g_capturePersist{ true }; // 是否额外把截图持久化为 PNG
static std::atomic<int> g_captureResult{ 0 };
static HANDLE g_captureDoneEvent = nullptr; // 手动重置事件

// 跨进程截图请求事件：script 进程可通过 OpenEvent/SetEvent 直接触发截图，
// 无需每次都启动 remote_capture_call.exe 进程。DLL 在 hkPresent 中以
// 非阻塞方式检查此事件，触发后执行截图并写入共享内存。
static const std::wstring& CaptureRequestEventName() {
    static const std::wstring name = MakePidScopedName(L"OnmyojiDx11CaptureRequest");
    return name;
}
static HANDLE g_crossProcessRequestEvent = nullptr; // auto-reset event

// 跨进程“新帧就绪”事件：SaveTextureToSharedMemory 写完一帧后 SetEvent，
// script 进程 WaitForSingleObject 等待此事件即可拿到新帧，无需以 2ms 间隔
// 轮询共享内存序号（每次轮询读 4 字节却要付一次完整的系统调用代价）。
// auto-reset：script 是唯一等待方，每请求一次消费一次信号；
// 读端拿到信号后仍按 sequence != prevSeq 二次确认，吃掉旧信号也不会误判。
static const std::wstring& CaptureReadyEventName() {
    static const std::wstring name = MakePidScopedName(L"OnmyojiDx11CaptureFrameReady");
    return name;
}
static HANDLE g_crossProcessReadyEvent = nullptr; // auto-reset event

// 共享内存句柄（在渲染线程首次截图时创建，受 g_deviceCs 保护）
static HANDLE g_sharedMapping = nullptr;
static void* g_sharedView = nullptr;

// === 坐标点击状态 ===
// 输出窗口及其后备缓冲区尺寸，在 hkPresent 中由 swap chain desc 更新。
// 点击工作线程读取 g_outputHwnd 用于 PostMessage。
static std::atomic<HWND> g_outputHwnd{ nullptr };
static std::atomic<uint32_t> g_backBufferW{ 0 };
static std::atomic<uint32_t> g_backBufferH{ 0 };

static HANDLE g_clickRequestEvent = nullptr;   // auto-reset，跨进程
static HANDLE g_clickSharedMapping = nullptr;
static void*  g_clickSharedView = nullptr;
static HANDLE g_clickThread = nullptr;
static std::atomic<bool> g_clickThreadStop{ false };
static CRITICAL_SECTION g_clickCs;             // 保护 g_clickSharedView 读写
static bool g_clickCsInited = false;

// ============================================================================
// 百鬼夜行实体扫描子系统（进程内 F 通道差分）。
// DLL 已注入游戏进程，直接读本进程可写内存做逐秒差分：float32 对 (x,y)
// 且 x 持续递减 = 从右向左行走的实体（式神/道具）。结果写入命名共享内存
// OnmyojiDx11EntityShared_{pid}，脚本进程 (qtTest) 映射读取实时实体表。
// 相比外部 NtReadVirtualMemory 方案：无跨进程调用开销（每轮 ~0.2s vs 4~16s），
// 无部分拷贝问题（VirtualQuery 校验过的已提交页直读不缺页），快照一致性更好。
// 算法与外部验证版 (ntdll-usermode-ram-read-write/GhostWalk) 对齐：
//   区域过滤/上限、float32 对判据、轨迹匹配半径、噪声簇丢弃均一致。
// 已知限制：heroId 为 ±512B 邻近 u32 ∈ [200,700] 的参考值（0x100 常量污染），
// 精确归属需后续 Python API / 包缓冲路径绑定。
// ============================================================================
static const uint32_t kEntityMagic    = 0x314E5445; // 'ENT1'
static const uint32_t kEntityVersion  = 1;
static const uint32_t kEntityCapacity = 128;        // 实体槽位上限

static HANDLE g_entityThread = nullptr;
static std::atomic<bool> g_entityThreadStop{ false };
static HANDLE g_entitySharedMapping = nullptr;
static void*  g_entitySharedView = nullptr;

static const std::wstring& EntitySharedName() {
    static const std::wstring name = MakePidScopedName(L"OnmyojiDx11EntityShared");
    return name;
}

#pragma pack(push, 4)
struct Dx11EntitySample {
    uint64_t addr;        // 最近观测的 x float32 地址（调试/后续精确归属用）
    float    x;           // 游戏坐标 x（追踪值）
    float    y;           // 邻居 +4 的 float（y，噪声较多仅供参考）
    float    vx;          // 速度（单位/秒，负值=向左）
    uint32_t heroId;      // ±512B 邻近 u32 ∈ [200,700] 最近匹配（0=无，参考值）
    uint32_t obs;         // 轨迹观测帧数
    char     name[32];    // UTF-8 名称（预留，当前版本为空串）
};
struct Dx11EntityShared {
    uint32_t magic;        // kEntityMagic
    uint32_t version;      // kEntityVersion
    uint32_t sequence;     // 每轮刷新自增
    uint32_t status;       // 0 = 有有效数据
    uint32_t entityCount;  // 本帧有效实体数
    uint32_t trackTotal;   // 名单总数（FairGhostList 长度）
    uint32_t beanNum;      // 豆子数
    uint32_t chooseIndex;  // 押注选择（0 基）
    uint32_t optionCount;  // 3 选 1 候选数
    uint32_t optionIds[4]; // 候选 id
    uint32_t scanMs;       // 保留（旧字段位）
    uint32_t reserved;
    Dx11EntitySample entities[kEntityCapacity];
};
#pragma pack(pop)

static void Log(const wchar_t* fmt, ...);   // 前置声明（正式定义在文件后段）

static bool EnsureEntityShared() {
    if (g_entitySharedView) return true;

    const size_t total = sizeof(Dx11EntityShared);
    g_entitySharedMapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        0, (DWORD)total, EntitySharedName().c_str());
    if (!g_entitySharedMapping) {
        Log(L"实体扫描 CreateFileMapping 失败: %lu", GetLastError());
        return false;
    }
    g_entitySharedView = MapViewOfFile(g_entitySharedMapping,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, total);
    if (!g_entitySharedView) {
        Log(L"实体扫描 MapViewOfFile 失败: %lu", GetLastError());
        CloseHandle(g_entitySharedMapping);
        g_entitySharedMapping = nullptr;
        return false;
    }

    auto* hdr = (Dx11EntityShared*)g_entitySharedView;
    hdr->magic = kEntityMagic;
    hdr->version = kEntityVersion;
    hdr->sequence = 0;
    hdr->status = 1;
    hdr->entityCount = 0;
    Log(L"实体扫描共享内存已创建: %ls (%llu 字节)",
        EntitySharedName().c_str(), (unsigned long long)total);
    return true;
}

// ==== 扫描参数（与外部验证版 ntdll-usermode-ram-read-write/GhostWalk 对齐）====
namespace entityscan {
    constexpr size_t kMinRegionBytes   = 16ull * 1024;
    constexpr size_t kMaxRegionBytes   = 256ull * 1024 * 1024;
    constexpr float  kNowMin           = -2000.0f;
    constexpr float  kNowMax           = 20000.0f;
    constexpr double kDeltaMin         = -300.0;
    constexpr double kDeltaMax         = -0.02;   // x 递减 = 右->左
    constexpr double kClusterGap       = 3.0;     // x 相邻行归簇间距
    constexpr size_t kClusterRowCap    = 60;      // 簇行数上限（超大簇=UI/动画噪声带）
    constexpr double kMatchRadius      = 30.0;
    constexpr double kTrackTimeout     = 12.0;    // 缺席超时（秒）
    constexpr int    kRegionRefreshEvery = 10;    // 每 N 轮刷新区域列表
    constexpr uint32_t kTrackHardCap   = 512;     // 轨迹数硬上限（防爆炸）

    struct Track {
        double   firstX = 0, lastX = 0, lastY = 0, vx = 0;
        uint64_t addr = 0;      // 最近观测的 x 地址
        uint32_t heroId = 0;    // ±512B 邻近 u32 最近匹配（0=无）
        uint32_t obs = 0;
        double   missedTime = 0;
        double   yMin = 1e30, yMax = -1e30;
        // 参与匹配的 |Δx| 极值：真实实体每帧位移几乎恒定，噪声抖动大
        double   dMin = 1e30, dMax = 0.0;
    };

    struct Mover { uint64_t addr; float x, y; double delta; };  // delta 仅用于诊断日志

    // SEH 保护的进程内区域拷贝（MinGW GCC 不支持 __try/__except，改用
    // NtReadVirtualMemory 读自身进程：内核态拷贝自带页校验、跨保留页
    // 返回 STATUS_PARTIAL_COPY + 已读字节数，永不缺页崩溃，语义与外部
    // 读取的 ReadPartial 完全一致（含部分读取容错）。
    // 性能：8MB 分块下 syscall 开销可忽略，吞吐 ~1-2 GB/s。
    static size_t CopySEH(void* dst, const void* src, size_t size) {
        using NtReadVirtualMemory_t = LONG (NTAPI*)(
            HANDLE, PVOID, PVOID, SIZE_T, PSIZE_T);
        static NtReadVirtualMemory_t readMem = nullptr;
        if (!readMem) {
            HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            if (!ntdll) return 0;
            readMem = reinterpret_cast<NtReadVirtualMemory_t>(
                GetProcAddress(ntdll, "NtReadVirtualMemory"));
            if (!readMem) return 0;
        }
        SIZE_T got = 0;
        readMem(GetCurrentProcess(), const_cast<PVOID>(src), dst,
            static_cast<SIZE_T>(size), &got);
        return static_cast<size_t>(got);
    }
} // namespace entityscan


// ============================================================================
// Python 对象探针（一次性）。
// 目的：确认 walk_pos_list 这类 Python 结构是否可读，从而绕开
// 「按地址对 float 做前后差分」的路线——CPython 2.7 的 float 是不可变对象，
// 每次赋值都新分配 PyFloatObject，地址必然翻腾，差分法注定无效。
// 做法：内存里搜 ASCII "walk_pos_list"（PyStringObject 的 ob_sval 内联存储），
// 反推对象头，再全盘搜指向该对象的指针（dict 的 key 槽），读相邻的 value
// 指针，最后按 PyListObject 布局 dump 前几个元素。
// 全部读取走 CopySEH，非法地址只是返回失败，不会崩。
// ============================================================================
namespace pyprobe {

static bool ReadSelf(uint64_t addr, void* dst, size_t size) {
    return entityscan::CopySEH(dst, reinterpret_cast<const void*>(addr), size) == size;
}

static uint64_t ReadU64(uint64_t addr, bool* ok = nullptr) {
    uint64_t v = 0;
    const bool r = ReadSelf(addr, &v, sizeof(v));
    if (ok) *ok = r;
    return v;
}

static double ReadF64(uint64_t addr) {
    double v = 0;
    ReadSelf(addr, &v, sizeof(v));
    return v;
}

// 自建区域表：探针不受扫描器的 16KB 下限约束，Python 的小 arena 也要覆盖
struct Reg { uint64_t base = 0; uint64_t size = 0; };

static std::vector<Reg> ListRegions() {
    std::vector<Reg> regs;
    MEMORY_BASIC_INFORMATION mbi {};
    LPCVOID addr = nullptr;
    while (VirtualQuery(addr, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const auto base = reinterpret_cast<uint64_t>(mbi.BaseAddress);
        const auto size = static_cast<uint64_t>(mbi.RegionSize);
        if (mbi.State == MEM_COMMIT
            && (mbi.Type == MEM_PRIVATE || mbi.Type == MEM_MAPPED)
            && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY
                | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
            && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
            && size >= 4096 && size <= (256ull << 20)) {
            regs.push_back({ base, size });
        }
        const auto next = base + size;
        if (next <= reinterpret_cast<uint64_t>(addr)) break;
        addr = reinterpret_cast<const void*>(next);
    }
    return regs;
}

// 读 PyStringObject 的字节内容；不是合法 str 返回 false
static bool ReadPyString(uint64_t obj, std::string& out) {
    if (obj < 0x10000) return false;
    bool ok = false;
    const uint64_t refcnt = ReadU64(obj, &ok);
    if (!ok || refcnt == 0 || refcnt > 1000000ull) return false;
    const uint64_t type = ReadU64(obj + 8);
    if (type < 0x10000) return false;
    const uint64_t size = ReadU64(obj + 16);
    if (size == 0 || size > 63) return false;
    char buf[64] = { 0 };
    if (!ReadSelf(obj + 32, buf, static_cast<size_t>(size) + 1)) return false;
    if (buf[size] != 0) return false;
    for (uint64_t i = 0; i < size; ++i) {
        const unsigned char c = static_cast<unsigned char>(buf[i]);
        if (!(isalnum(c) || c == '_' || c == '.' || c == '-')) return false;
    }
    out.assign(buf, static_cast<size_t>(size));
    return true;
}

struct Candidate { std::string key; uint64_t dictAddr = 0; uint64_t value = 0; };

// 校验并检查一个疑似 dict 对象
static void CheckDictObject(uint64_t obj, uint64_t table, uint64_t mask,
                            uint64_t used, std::vector<Candidate>& out,
                            std::vector<std::string>& seen) {
    (void)used;
    const uint64_t entries = mask + 1;
    if (entries == 0 || entries > 4096) return;
    std::vector<uint8_t> raw(static_cast<size_t>(entries) * 16);
    if (!ReadSelf(table, raw.data(), raw.size())) return;

    static const char* const kKeys[] = {
        "walk_pos_list", "rewardHeroList", "lsw", "gameid", "walk_list", "heroList"
    };

    for (uint64_t i = 0; i < entries; ++i) {
        uint64_t key = 0, value = 0;
        memcpy(&key, raw.data() + i * 16, 8);
        memcpy(&value, raw.data() + i * 16 + 8, 8);
        if (key < 0x10000 || value < 0x10000) continue;
        std::string name;
        if (!ReadPyString(key, name)) continue;
        // 记录见过的 key 名（去重、限 48 条），未命中目标时用于换锚点
        if (name.size() <= 32 && seen.size() < 48) {
            bool dup = false;
            for (const auto& e : seen) if (e == name) { dup = true; break; }
            if (!dup) seen.push_back(name);
        }
        for (const char* want : kKeys) {
            if (name == want) {
                out.push_back({ name, obj, value });
                break;
            }
        }
    }
}

// 诊断：把候选的头部与前几个 entry 原样打出来，用于确认对象布局
static int g_dumpedCandidates = 0;

static void DumpCandidate(uint64_t obj, uint64_t table, uint64_t mask, uint64_t used) {
    uint64_t ref = ReadU64(obj), type = ReadU64(obj + 8);
    uint64_t fill = ReadU64(obj + 16), usedV = ReadU64(obj + 24);
    uint64_t maskV = ReadU64(obj + 32), tableV = ReadU64(obj + 40);
    Log(L"  候选 0x%llx ref=%llu type=0x%llx fill=%llu used=%llu mask=%llu table=0x%llx",
        (unsigned long long)obj, (unsigned long long)ref, (unsigned long long)type,
        (unsigned long long)fill, (unsigned long long)usedV,
        (unsigned long long)maskV, (unsigned long long)tableV);

    const uint64_t entries = (mask > 64 ? 64 : mask + 1);
    for (uint64_t i = 0; i < entries; ++i) {
        const uint64_t key = ReadU64(table + i * 16);
        const uint64_t val = ReadU64(table + i * 16 + 8);
        if (key < 0x10000) continue;
        const uint64_t kref = ReadU64(key), ktype = ReadU64(key + 8);
        const uint64_t ksize = ReadU64(key + 16), khash = ReadU64(key + 24);
        char sval[24] = { 0 };
        ReadSelf(key + 32, sval, 16);
        Log(L"    entry[%llu] key=0x%llx val=0x%llx | kref=%llu ktype=0x%llx ksize=%lld hash=0x%llx sval=%hs",
            (unsigned long long)i, (unsigned long long)key, (unsigned long long)val,
            (unsigned long long)kref, (unsigned long long)ktype, (long long)ksize,
            (unsigned long long)khash, sval);
        break;
    }
}

// ============================================================================
// 直接借用游戏自己的 CPython：onmyoji.exe 导出了完整 C API
// （PyGILState_Ensure / PyRun_SimpleString / PyDict_Type…）。
// 在进程内跑一小段脚本，让解释器自己去 gc 里找 walk_pos_list，
// 完全不依赖内存布局、对象地址或加密。
// ============================================================================
static void RunPyScript(HMODULE self)
{
    HMODULE exe = GetModuleHandleW(nullptr);
    auto gilEnsure = reinterpret_cast<int (*)(void)>(GetProcAddress(exe, "PyGILState_Ensure"));
    auto gilRelease = reinterpret_cast<void (*)(int)>(GetProcAddress(exe, "PyGILState_Release"));
    auto run = reinterpret_cast<int (*)(const char*)>(GetProcAddress(exe, "PyRun_SimpleString"));
    if (!run) {
        Log(L"Python: PyRun_SimpleString 未导出，放弃脚本方案");
        return;
    }

    wchar_t dllPath[MAX_PATH] = { 0 };
    GetModuleFileNameW(self, dllPath, MAX_PATH);
    std::wstring wdir(dllPath);
    const size_t slash = wdir.find_last_of(L"\\/");
    wdir = (slash == std::wstring::npos) ? std::wstring() : wdir.substr(0, slash + 1);
    char dirA[MAX_PATH * 2] = { 0 };
    WideCharToMultiByte(CP_ACP, 0, wdir.c_str(), -1, dirA, sizeof(dirA), nullptr, nullptr);
    std::string dir(dirA);
    for (char& c : dir) if (c == '\\') c = '/';

    const std::string outPath = dir + "pyprobe_out.txt";
    const std::string errPath = dir + "pyerr.txt";
    const std::string pyPath  = dir + "pyprobe_script.py";

    auto fill = [](std::string tpl, const char* token, const std::string& value) {
        const size_t pos = tpl.find(token);
        if (pos != std::string::npos) tpl.replace(pos, strlen(token), value);
        return tpl;
    };

    // 用 C++ 原始字符串构造脚本：反斜杠原样进入 Python，不再有转义层级
    static const char* kSetup = R"PY(
import sys
_o_out, _o_err = sys.stdout, sys.stderr
_f = open(r"@ERR@", "w", buffering=1)
sys.stderr = _f
sys.stdout = _f
)PY";

    static const char* kScript = R"PY(
import sys, gc, traceback
p = r"@OUT@"
try:
    lines = []
    # 行走阶段的活动场景可能是 GhostWalkScene，按「实体数最多」挑
    cands = []
    for o in gc.get_objects():
        try:
            t = type(o).__name__
            if t in ('GhostWalkGambleScene', 'GhostWalkScene'):
                n = len(getattr(o, 'entities', {}) or {})
                cands.append((n, t, o))
        except Exception:
            pass
    cands.sort(key=lambda x: -x[0])
    lines.append('scenes=' + ','.join('%s:%d' % (c[1], c[0]) for c in cands[:6]))
    if not cands:
        lines.append('NO SCENE')
    else:
        sc = cands[0][2]
        lines.append('picked=%s entities=%d' % (cands[0][1], cands[0][0]))
        lines.append('gameState=%s' % getattr(sc, 'gameState', None))
        for name in ('entities', 'heroEntities', 'monsterEntities', 'npcEntities'):
            d = getattr(sc, name, None)
            if type(d) is dict:
                lines.append('%s n=%d' % (name, len(d)))
        for name in ('monsterEntities', 'heroEntities', 'entities'):
            d = getattr(sc, name, None)
            if type(d) is dict and len(d) > 0:
                k = list(d.keys())[0]
                e = d[k]
                lines.append('ENTITY %s key=%s type=%s' % (name, k, type(e).__name__))
                dd = getattr(e, '__dict__', None)
                if type(dd) is dict:
                    for kk in list(dd.keys())[:45]:
                        try:
                            lines.append('   %s = %s' % (kk, repr(dd[kk])[:160]))
                        except Exception:
                            pass
                break
        ms = [m for m in dir(sc) if any(t in m.lower() for t in ('pos', 'screen', 'world', 'camera', 'pick'))]
        lines.append('scene_pos_methods=' + ','.join(ms)[:400])
except:
    lines.append(traceback.format_exc())
try:
    f = open(p, 'w')
    f.write('\n'.join(lines))
    f.close()
except:
    pass
)PY";

    const std::string setup = fill(kSetup, "@ERR@", errPath);
    const std::string script = fill(kScript, "@OUT@", outPath);

    if (FILE* fp = fopen(pyPath.c_str(), "wb")) {
        fwrite(script.data(), 1, script.size(), fp);
        fclose(fp);
    }

    int st = gilEnsure ? gilEnsure() : 0;
    run(setup.c_str());
    const std::string execCmd =
        "exec(compile(open(r\"" + pyPath + "\").read(), 'pyprobe', 'exec'))";
    Log(L"Python: 执行 %hs", pyPath.c_str());
    const int rc = run(execCmd.c_str());
    run("import sys\ntry:/n    sys.stdout, sys.stderr = _o_out, _o_err\n    _f.close()\nexcept:/n    pass\n");
    if (gilRelease && st) gilRelease(st);

    Log(L"Python: 执行结束 rc=%d，输出 %hs / 错误 %hs", rc,
        outPath.c_str(), errPath.c_str());
    if (rc != 0) {
        auto errFetch = reinterpret_cast<void (*)(void**, void**, void**)>(GetProcAddress(exe, "PyErr_Fetch"));
        auto objStr = reinterpret_cast<void* (*)(void*)>(GetProcAddress(exe, "PyObject_Str"));
        auto asUtf8 = reinterpret_cast<const char* (*)(void*)>(GetProcAddress(exe, "PyUnicode_AsUTF8"));
        if (errFetch && objStr) {
            void* etype = nullptr; void* evalue = nullptr; void* etb = nullptr;
            errFetch(&etype, &evalue, &etb);
            if (evalue) {
                void* text = objStr(evalue);
                const char* utf8 = (text && asUtf8) ? asUtf8(text) : nullptr;
                Log(L"Python 异常: %hs", utf8 ? utf8 : "(无法转成文本)");
            }
        }
    }
}

// ============================================================================
// 百鬼夜行名单读取（正式路径）。
// 游戏是 Python 3，场景对象 scenemembers.GhostWalkGambleScene.GhostWalkGambleScene
// 上直接挂着：
//   GhostList     当前行走中的式神 id 列表
//   FairGhostList 本轮全部式神 id（一轮 36 个）
//   BeanNum / index / chooseIndex 等状态
// 做法：注入时在 __main__ 里定义一次 _gw_find/_gw_poll（gc 只扫一次，结果缓存），
// 之后每秒只调 _gw_poll，把名单写进状态文件，C++ 侧读文件填共享内存。
// ============================================================================
static std::string g_gwStatePath;

static std::string ProbeFlagPath(HMODULE self)
{
    wchar_t dllPath[MAX_PATH] = { 0 };
    GetModuleFileNameW(self, dllPath, MAX_PATH);
    std::wstring wdir(dllPath);
    const size_t slash = wdir.find_last_of(L"\\/");
    wdir = (slash == std::wstring::npos) ? std::wstring() : wdir.substr(0, slash + 1);
    char dirA[MAX_PATH * 2] = { 0 };
    WideCharToMultiByte(CP_ACP, 0, wdir.c_str(), -1, dirA, sizeof(dirA), nullptr, nullptr);
    std::string dir(dirA);
    for (char& c : dir) if (c == '\\') c = '/';
    return dir + "probe_entities.flag";
}

static void EnsureGwBridge(HMODULE self)
{
    HMODULE exe = GetModuleHandleW(nullptr);
    auto run = reinterpret_cast<int (*)(const char*)>(GetProcAddress(exe, "PyRun_SimpleString"));
    auto gilEnsure = reinterpret_cast<int (*)(void)>(GetProcAddress(exe, "PyGILState_Ensure"));
    auto gilRelease = reinterpret_cast<void (*)(int)>(GetProcAddress(exe, "PyGILState_Release"));
    if (!run) return;

    wchar_t dllPath[MAX_PATH] = { 0 };
    GetModuleFileNameW(self, dllPath, MAX_PATH);
    std::wstring wdir(dllPath);
    const size_t slash = wdir.find_last_of(L"\\/");
    wdir = (slash == std::wstring::npos) ? std::wstring() : wdir.substr(0, slash + 1);
    char dirA[MAX_PATH * 2] = { 0 };
    WideCharToMultiByte(CP_ACP, 0, wdir.c_str(), -1, dirA, sizeof(dirA), nullptr, nullptr);
    std::string dir(dirA);
    for (char& c : dir) if (c == '\\') c = '/';
    g_gwStatePath = dir + "gw_state.txt";

    static const char* kBridge = R"PY(
import gc
_gw = None
def _gw_find():
    # 同类型可能有多个实例（面板场景/行走场景），取 FairGhostList 最长的那个
    global _gw
    best = None
    bestn = -1
    for o in gc.get_objects():
        try:
            if type(o).__name__ == 'GhostWalkGambleScene' and hasattr(o, 'FairGhostList'):
                n = len(getattr(o, 'FairGhostList') or [])
                if n > bestn:
                    bestn = n
                    best = o
        except Exception:
            pass
    if best is None:
        return False
    _gw = best
    return True
def _gw_poll(path):
    global _gw
    # 缓存的实例可能已被销毁或清空（换场景/回合结束），空了就重扫
    if _gw is not None:
        try:
            if len(getattr(_gw, 'FairGhostList', []) or []) == 0:
                _gw = None
        except Exception:
            _gw = None
    if _gw is None and not _gw_find():
        fh = open(path, 'w')
        fh.write('none')
        fh.close()
        return 'none'
    try:
        g = list(getattr(_gw, 'GhostList', []) or [])
        f = list(getattr(_gw, 'FairGhostList', []) or [])
        bean = int(getattr(_gw, 'BeanNum', -1))
        idx = int(getattr(_gw, 'index', -1))
        choose = int(getattr(_gw, 'chooseIndex', -1))
        s = '%d|%d|%d|%d|%s|%s' % (idx, bean, choose, len(f),
                                   ','.join(str(x) for x in g),
                                   ','.join(str(x) for x in f))
        fh = open(path, 'w')
        fh.write(s)
        fh.close()
        return s
    except Exception as e:
        return 'err ' + str(e)
)PY";

    const int st = gilEnsure ? gilEnsure() : 0;
    run(kBridge);
    if (gilRelease && st) gilRelease(st);
    Log(L"Python: 名单桥已装载，状态文件 %hs", g_gwStatePath.c_str());
}

// 读状态文件并填充共享内存帧；返回是否有有效名单
static uint32_t FillGhostFrame(Dx11EntityShared& frame)
{
    if (g_gwStatePath.empty()) return 0;
    FILE* fp = fopen(g_gwStatePath.c_str(), "rb");
    if (!fp) return 0;
    char buf[8192] = { 0 };
    const size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (n == 0) return 0;
    buf[n] = 0;

    // 格式: index|bean|choose|count|ghostcsv|faircsv
    char* p1 = strchr(buf, '|'); if (!p1) return 0; *p1 = 0;
    char* p2 = strchr(p1 + 1, '|'); if (!p2) return 0; *p2 = 0;
    char* p3 = strchr(p2 + 1, '|'); if (!p3) return 0; *p3 = 0;
    char* p4 = strchr(p3 + 1, '|'); if (!p4) return 0; *p4 = 0;
    char* p5 = strchr(p4 + 1, '|'); if (!p5) return 0; *p5 = 0;
    const int idx = atoi(buf);
    const int bean = atoi(p1 + 1);
    const int choose = atoi(p2 + 1);
    const int count = atoi(p3 + 1);
    const char* ghostCsv = p4 + 1;
    const char* fairCsv = p5 + 1;

    // 以 FairGhostList 为准逐条写入；x=序号，y=1 表示当前行走中
    uint32_t n2 = 0;
    const char* cur = fairCsv;
    while (*cur && n2 < kEntityCapacity) {
        char* end = nullptr;
        const long id = strtol(cur, &end, 10);
        if (end == cur) break;
        cur = (*end == ',') ? end + 1 : end;

        auto& e = frame.entities[n2];
        e.addr = static_cast<uint64_t>(id) | (static_cast<uint64_t>(n2) << 32);  // 每条唯一，避免上层按 addr 去重折叠
        e.x = static_cast<float>(n2);
        e.y = 0.0f;
        e.vx = 0.0f;
        e.heroId = static_cast<uint32_t>(id);
        e.obs = static_cast<uint32_t>(count);
        memset(e.name, 0, sizeof(e.name));
        ++n2;
    }

    // 3 选 1 候选（押注阶段 = GhostList）
    uint32_t oc = 0;
    const char* g = ghostCsv;
    while (*g && oc < 4) {
        char* ge = nullptr;
        const long gid = strtol(g, &ge, 10);
        if (ge == g) break;
        frame.optionIds[oc++] = static_cast<uint32_t>(gid);
        g = (*ge == ',') ? ge + 1 : ge;
    }
    for (uint32_t k = oc; k < 4; ++k) frame.optionIds[k] = 0;

    frame.entityCount = n2;
    frame.trackTotal = static_cast<uint32_t>(count);
    frame.optionCount = oc;
    frame.beanNum = static_cast<uint32_t>(bean);
    frame.chooseIndex = static_cast<uint32_t>(choose);
    frame.status = n2 ? 0 : 1;
    (void)idx;
    return n2;
}

// 全盘结构化枚举 PyDictObject，按 key 名匹配
static void RunDictProbe() {
    const auto regs = ListRegions();
    size_t candidates = 0, matched = 0;
    std::vector<Candidate> hits;
    std::vector<std::string> seenKeys;
    std::vector<uint8_t> buf;

    for (const auto& r : regs) {
        const uint64_t chunk = 8ull << 20;
        for (uint64_t off = 0; off < r.size; off += chunk) {
            const uint64_t n = (std::min)(chunk, r.size - off);
            buf.resize(static_cast<size_t>(n));
            if (entityscan::CopySEH(buf.data(),
                    reinterpret_cast<const void*>(r.base + off), static_cast<size_t>(n))
                < n) continue;

            for (uint64_t i = 0; i + 48 <= n; i += 8) {
                uint64_t refcnt = 0, type = 0, fill = 0, used = 0, mask = 0, table = 0;
                memcpy(&refcnt, buf.data() + i, 8);
                if (refcnt == 0 || refcnt > 1000000ull) continue;
                memcpy(&type, buf.data() + i + 8, 8);
                if (type < 0x10000) continue;
                memcpy(&fill, buf.data() + i + 16, 8);
                memcpy(&used, buf.data() + i + 24, 8);
                if (used == 0 || used > 2048 || fill < used || fill > 8192) continue;
                memcpy(&mask, buf.data() + i + 32, 8);
                if (mask < 7 || mask > 4095 || (mask & (mask + 1)) != 0) continue;
                memcpy(&table, buf.data() + i + 40, 8);
                if (table < 0x10000) continue;

                ++candidates;
                if (g_dumpedCandidates < 3) {
                    ++g_dumpedCandidates;
                    DumpCandidate(r.base + off + i, table, mask, used);
                }
                if (candidates > 4000 || hits.size() >= 8) continue;
                CheckDictObject(r.base + off + i, table, mask, used, hits, seenKeys);
            }
        }
    }

    if (!hits.empty()) {
        matched = hits.size();
        Log(L"Python dict 探针: 候选 %llu, 命中 %llu", (unsigned long long)candidates,
            (unsigned long long)matched);
        for (const auto& h : hits) {
            Log(L"  dict=0x%llx key=%hs value=0x%llx",
                (unsigned long long)h.dictAddr, h.key.c_str(),
                (unsigned long long)h.value);
            // value 多半是 list：dump 头与前几个元素
            const uint64_t ref = ReadU64(h.value);
            const uint64_t type = ReadU64(h.value + 8);
            const uint64_t size = ReadU64(h.value + 16);
            const uint64_t item = ReadU64(h.value + 24);
            Log(L"    value ref=%llu type=0x%llx size=%lld ob_item=0x%llx",
                (unsigned long long)ref, (unsigned long long)type,
                (long long)size, (unsigned long long)item);
            if (size > 0 && size < 4096 && item > 0x10000) {
                const uint64_t k = (std::min)(size, (uint64_t)4);
                for (uint64_t e = 0; e < k; ++e) {
                    const uint64_t el = ReadU64(item + e * 8);
                    if (el < 0x10000) continue;
                    const uint64_t esz = ReadU64(el + 16);
                    Log(L"      elem[%llu]=0x%llx size=%lld d16=%.2f d24=%.2f d32=%.2f",
                        (unsigned long long)e, (unsigned long long)el, (long long)esz,
                        ReadF64(el + 16), ReadF64(el + 24), ReadF64(el + 32));
                }
            }
        }
    } else {
        Log(L"Python dict 探针: 区域 %llu, 候选 %llu, 未命中目标 key",
            (unsigned long long)regs.size(), (unsigned long long)candidates);
        // 把抓到的 key 名打出来，便于换锚点（每行 8 个）
        std::string line;
        for (size_t i = 0; i < seenKeys.size(); ++i) {
            line += seenKeys[i];
            line += (i + 1) % 8 == 0 ? "\n" : " ";
        }
        if (!line.empty()) {
            Log(L"  见过的 key 名: %hs", line.c_str());
        }
    }
}

} // namespace pyprobe

static DWORD WINAPI EntityScanWorkerThread(LPVOID) {
    if (!EnsureEntityShared()) return 1;
    pyprobe::EnsureGwBridge(g_hModule);

    // 只跑 Python dict 探针，不再做整地址空间差分。
    // 原 F 通道（按地址 diff float32）已证明只产出噪声：CPython 的 float 是
    // 不可变对象、赋值即换地址，且每轮要额外常驻 1.2GB 快照、耗时 6~8 秒，
    // 进场时与游戏自身分配撞车会直接闪退。这里保留 seq 心跳与探针。
    uint32_t seq = 0;
    int passCount = 0;
    while (!g_entityThreadStop.load()) {
        Sleep(1000);
        if (g_entityThreadStop.load()) break;

        ++passCount;

        Dx11EntityShared frame { };
        frame.magic = kEntityMagic;
        frame.version = kEntityVersion;
        frame.status = 1;
        frame.sequence = ++seq;

        // 每秒让游戏自己的 Python 刷新一次名单，再读回来填帧
        if (passCount >= 3) {
            HMODULE exe = GetModuleHandleW(nullptr);
            auto run = reinterpret_cast<int (*)(const char*)>(
                GetProcAddress(exe, "PyRun_SimpleString"));
            auto gilEnsure = reinterpret_cast<int (*)(void)>(
                GetProcAddress(exe, "PyGILState_Ensure"));
            auto gilRelease = reinterpret_cast<void (*)(int)>(
                GetProcAddress(exe, "PyGILState_Release"));
            if (run && !pyprobe::g_gwStatePath.empty()) {
                char cmd[512];
                snprintf(cmd, sizeof(cmd), "_gw_poll(r'%s')", pyprobe::g_gwStatePath.c_str());
                // GIL 竞争退避：一次调用超过 400ms 说明在和游戏抢锁，跳过后续几次
                static int backoff = 0;
                if (backoff > 0) {
                    --backoff;
                } else {
                    static auto errClear = reinterpret_cast<void (*)(void)>(
                        GetProcAddress(exe, "PyErr_Clear"));
                    const DWORD t0 = GetTickCount();
                    const int st = gilEnsure ? gilEnsure() : 0;
                    const int prc = run(cmd);
                    if (prc != 0 && errClear) errClear();   // 不清会把悬空异常留给后续调用
                    if (gilRelease && st) gilRelease(st);
                    if (GetTickCount() - t0 > 400) backoff = 5;
                }
            }
            pyprobe::FillGhostFrame(frame);
        }

        if (g_entitySharedView) {
            memcpy(g_entitySharedView, &frame, sizeof(frame));
        }

        // 重探针改为「看到标志文件才跑一次」，避免频繁占用 GIL 拖死游戏
        {
            static const std::string flag = pyprobe::ProbeFlagPath(g_hModule);
            if (!flag.empty() && GetFileAttributesA(flag.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileA(flag.c_str());
                pyprobe::RunPyScript(g_hModule);
            }
        }
    }
    return 0;
}


// 线程安全的日志系统初始化
static void InitLogSystem() {
    static volatile long s_initialized = 0;
    if (InterlockedCompareExchange(&s_initialized, 1, 0) == 0) {
        InitializeCriticalSection(&g_logCs);
        g_logInited = true;
    }
}

// 获取有效日志路径
static std::wstring GetEffectiveLogPath() {
    EnterCriticalSection(&g_logCs);
    std::wstring p = g_logPath; // 获取副本
    LeaveCriticalSection(&g_logCs);

    if (!p.empty()) return p;

    wchar_t buf[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, buf);
    if (n == 0 || n > MAX_PATH) return L"C:\\dx11_hook_log.txt";

    std::wstring s = buf;
    if (s.back() != L'\\' && s.back() != L'/') s.push_back(L'\\');
    s += L"dx11_hook_log.txt";
    return s;
}

// 日志写入函数
static void Log(const wchar_t* fmt, ...) {
    if (g_logShutdown.load()) return; // 日志已停机：不再进入（可能已删除的）临界区
    if (!g_logInited) InitLogSystem();

    EnterCriticalSection(&g_logCs);
    std::wstring path = GetEffectiveLogPath();

    FILE* f = nullptr;
    _wfopen_s(&f, path.c_str(), L"a+, ccs=UTF-8");
    if (!f) {
        LeaveCriticalSection(&g_logCs);
        return;
    }

    // 写入时间戳
    fwprintf(f, L"%llu: ", GetTickCount64());

    // 格式化并写入日志内容
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);

    fwprintf(f, L"\n");
    fflush(f); // 确保数据刷新到文件
    fclose(f);

    LeaveCriticalSection(&g_logCs);
}

// 等待原子计数归零（1ms 轮询，带超时）。超时返回 false：调用方应放弃
// 卸载而不是冒险 unmap——保持已禁用状态、模块常驻不释放，宁可泄漏不崩溃。
static bool WaitForDrain(std::atomic<int>& count, DWORD timeoutMs) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (count.load() != 0) {
        if (GetTickCount64() >= deadline) return false;
        Sleep(1);
    }
    return true;
}

// 导出 API 在途计数守卫：StopHookAndCleanup 删除临界区/卸载模块前等待
// g_apiCallCount 归零，避免远程调用线程仍在执行 DLL 代码时 unmap。
struct ApiCallGuard {
    ApiCallGuard() { g_apiCallCount.fetch_add(1); }
    ~ApiCallGuard() { g_apiCallCount.fetch_sub(1); }
};

// 修改StopHookAndCleanup函数，在最后添加自卸载
extern "C" __declspec(dllexport) DWORD StopHookAndCleanup() {
    if (g_cleanupInProgress.exchange(true)) {
        Log(L"清理已在进行中，跳过重复调用");
        return 0;
    }

    Log(L"StopHookAndCleanup 被调用 - 开始清理过程");

    // 1) 先置停止标志：hkPresent 此后透传原始 Present，InitThread 若尚未
    //    安装钩子则直接跳过。必须发生在任何等待之前，与 hkPresent 中
    //    “先计数、再检查停止标志”配对（两者均为顺序一致原子操作），保证
    //    任何交错下在途线程都能被等待方观测到。
    g_hookStopped.store(true);

    // 2) 等待初始化线程退出：避免 HookPresent 中的 MinHook 安装与下面的
    //    Disable/Uninitialize 并发操作 MinHook 内部状态。
    if (g_hookThread) {
        if (WaitForSingleObject(g_hookThread, 3000) != WAIT_OBJECT_0) {
            Log(L"等待初始化线程退出超时，放弃清理以避免崩溃");
            return 0;
        }
        CloseHandle(g_hookThread);
        g_hookThread = nullptr;
    }

    // 3) 禁用所有 MinHook 钩子：此后新的 Present 调用直接进入原始函数，
    //    不再经过 hkPresent。
    MH_STATUS mhStatus = MH_DisableHook(MH_ALL_HOOKS);
    if (mhStatus != MH_OK) {
        Log(L"MH_DisableHook 失败，状态: %d", mhStatus);
    }

    // 4) 排空正在 hkPresent 内执行的渲染线程。
    //    原实现为固定 Sleep(100)：低帧率、或一次截图（含 PNG 编码耗时
    //    数百毫秒）恰好在途时，100ms 不足以让渲染线程离开 DLL 代码，
    //    随后 MH_Uninitialize 释放 trampoline、unmap 模块导致闪退。
    //    现改为等待计数归零；超时则放弃卸载（保持已禁用状态，模块常驻）。
    if (!WaitForDrain(g_inHookCount, 5000)) {
        Log(L"等待渲染线程退出 hkPresent 超时 (inHook=%d)，放弃卸载",
            g_inHookCount.load());
        return 0;
    }

    // 唤醒任何正在等待截图完成的远程线程，避免其一直阻塞。
    g_captureRequested.store(false);
    if (g_captureDoneEvent) {
        g_captureResult.store(0);
        SetEvent(g_captureDoneEvent);
    }

    // 关闭跨进程截图请求事件
    if (g_crossProcessRequestEvent) {
        CloseHandle(g_crossProcessRequestEvent);
        g_crossProcessRequestEvent = nullptr;
        Log(L"跨进程截图请求事件已关闭");
    }

    // 关闭跨进程“新帧就绪”事件
    if (g_crossProcessReadyEvent) {
        CloseHandle(g_crossProcessReadyEvent);
        g_crossProcessReadyEvent = nullptr;
        Log(L"跨进程新帧就绪事件已关闭");
    }

    // === 点击功能清理 ===
    // 置停止标志并唤醒工作线程；必须等它退出后才能删除其使用的临界区。
    g_clickThreadStop.store(true);
    if (g_clickRequestEvent) SetEvent(g_clickRequestEvent); // 唤醒工作线程使其退出
    if (g_clickThread) {
        if (WaitForSingleObject(g_clickThread, 2000) != WAIT_OBJECT_0) {
            Log(L"点击工作线程未在超时内退出，放弃清理以避免崩溃");
            return 0;
        }
        CloseHandle(g_clickThread);
        g_clickThread = nullptr;
        Log(L"点击工作线程已结束");
    }

    // === 实体扫描清理 ===
    // 扫描线程每秒自醒（Sleep 1000ms），置标志后最多等一个周期。
    g_entityThreadStop.store(true);
    if (g_entityThread) {
        if (WaitForSingleObject(g_entityThread, 3000) != WAIT_OBJECT_0) {
            Log(L"实体扫描线程未在超时内退出，放弃清理以避免崩溃");
            return 0;
        }
        CloseHandle(g_entityThread);
        g_entityThread = nullptr;
        Log(L"实体扫描线程已结束");
    }

    // === 排空在途的导出 API 调用（CaptureFrame/InjectClick 等远程线程）===
    // 这些线程已被上文唤醒，或通过各自的 g_hookStopped 检查快速退出。
    // 必须等它们全部离开后才能删除它们使用过的临界区并卸载模块。
    if (!WaitForDrain(g_apiCallCount, 5000)) {
        Log(L"等待在途远程 API 调用退出超时 (apiCalls=%d)，放弃卸载",
            g_apiCallCount.load());
        return 0;
    }

    // 此后不再有任何其它线程执行 DLL 代码（渲染线程、初始化线程、点击
    // 工作线程、远程调用线程均已离开），以下资源清理可以安全进行。
    if (g_clickRequestEvent) {
        CloseHandle(g_clickRequestEvent);
        g_clickRequestEvent = nullptr;
    }
    if (g_clickSharedView) {
        UnmapViewOfFile(g_clickSharedView);
        g_clickSharedView = nullptr;
    }
    if (g_clickSharedMapping) {
        CloseHandle(g_clickSharedMapping);
        g_clickSharedMapping = nullptr;
        Log(L"点击共享内存已释放");
    }
    if (g_clickCsInited) {
        DeleteCriticalSection(&g_clickCs);
        g_clickCsInited = false;
    }

    // 安全清理D3D资源
    IDXGISwapChain* oldSwap = g_swap.exchange(nullptr);
    if (oldSwap) {
        Log(L"g_swap 重置为 null (原为 %p)", oldSwap);
    }

    g_initialized.store(false);

    // 不在此(远程)线程上对 immediate context 提交任何命令(如 ClearState/Flush)，
    // 因为那会与游戏渲染线程竞争同一个 context。这里只做引用计数释放
    // (Release 内部是线程安全的原子操作)，并用临界区确保不会与渲染线程中
    // 正在进行的截图操作重叠。
    if (g_deviceCsInited) EnterCriticalSection(&g_deviceCs);
    if (g_context) {
        g_context->Release();
        g_context = nullptr;
        Log(L"g_context 已释放");
    }
    if (g_device) {
        g_device->Release();
        g_device = nullptr;
        Log(L"g_device 已释放");
    }
    if (g_sharedView) {
        UnmapViewOfFile(g_sharedView);
        g_sharedView = nullptr;
    }
    if (g_sharedMapping) {
        CloseHandle(g_sharedMapping);
        g_sharedMapping = nullptr;
        Log(L"共享内存已释放");
    }
    if (g_deviceCsInited) LeaveCriticalSection(&g_deviceCs);

    // 3. 卸载MinHook
    Log(L"正在取消初始化 MinHook");
    mhStatus = MH_Uninitialize();
    if (mhStatus != MH_OK) {
        Log(L"MH_Uninitialize 失败，状态: %d", mhStatus);
    } else {
        Log(L"MinHook 取消初始化成功");
    }

    // 4. 清理日志系统（最后一批日志，随后停机）
    Log(L"StopHookAndCleanup 完成成功");

    if (g_captureDoneEvent) {
        CloseHandle(g_captureDoneEvent);
        g_captureDoneEvent = nullptr;
    }

    if (g_deviceCsInited) {
        DeleteCriticalSection(&g_deviceCs);
        g_deviceCsInited = false;
    }

    Log(L"准备卸载 DLL (hModule=%p)", g_hModule);

    // 5. 日志停机：置位后 Log() 直接返回——包括 unmap 触发的
    //    DLL_PROCESS_DETACH 中的调用。原实现在 DeleteCriticalSection 之后
    //    仍调用 Log（此处及 DLL 分离时），是退出闪退的根源之一。
    g_logShutdown.store(true);
    if (g_logInited) {
        DeleteCriticalSection(&g_logCs);
        g_logInited = false;
    }

    // 6. 收尾余量：计数归零的线程可能停在“fetch_sub 之后、函数返回之前”
    //    的几条指令上（恰被调度器抢占）。短暂等待覆盖该窗口再卸载。
    Sleep(50);

    // 7. 自卸载：FreeLibraryAndExitThread 专为“线程可能仍执行本 DLL 代码”
    //    的场景设计——递减引用计数、（若降为 0 则 unmap）并直接从 kernel32
    //    退出线程，不再返回本 DLL 代码。
    if (g_hModule) {
        g_selfUnloading = true; // 标记为自卸载
        FreeLibraryAndExitThread(g_hModule, 1);
    }

    return 1;
}

// 检查是否已停止
extern "C" __declspec(dllexport) BOOL IsHookStopped() {
    return g_hookStopped.load();
}

// 添加状态查询接口
extern "C" __declspec(dllexport) bool IsHookInitialized() {
    return g_initialized.load() && g_swap.load() != nullptr && g_device != nullptr && g_context != nullptr;
}

// 导出接口：设置日志路径（线程安全）
extern "C" __declspec(dllexport) void SetLogPath(const wchar_t* path) {
    ApiCallGuard apiGuard;
    InitLogSystem();
    EnterCriticalSection(&g_logCs);

    if (path && wcslen(path) > 0) {
        g_logPath = path;
    } else {
        g_logPath.clear();
    }

    // 获取 g_logPath 的副本，用于日志记录
    std::wstring logPathToLog = g_logPath;
    LeaveCriticalSection(&g_logCs);

    // 使用副本记录日志，避免竞争条件
    Log(L"日志路径设置为: %ls", logPathToLog.empty() ? L"<TEMP>" : logPathToLog.c_str());

    // 注入瞬间（DllMain）的初始化日志写入时日志路径尚未设置，只能落到
    // %TEMP% 回退文件；此处补记关键子系统状态，保证正式日志可见完整注入链路。
    Log(L"注入状态补记: 截图请求事件=%ls, 新帧就绪事件=%ls, 点击请求事件=%ls, 钩子已停止=%d",
        g_crossProcessRequestEvent ? L"已创建" : L"未创建",
        g_crossProcessReadyEvent ? L"已创建" : L"未创建",
        g_clickRequestEvent ? L"已创建" : L"未创建",
        (int)g_hookStopped.load());
}

// 确保命名共享内存已创建（仅在渲染线程、持有 g_deviceCs 时调用）。
static bool EnsureSharedMemory() {
    if (g_sharedView) return true;

    const size_t total = sizeof(Dx11CaptureShared) +
        (size_t)kDx11SharedMaxW * kDx11SharedMaxH * 4;

    g_sharedMapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        (DWORD)(total >> 32), (DWORD)(total & 0xFFFFFFFF), CaptureSharedName().c_str());
    if (!g_sharedMapping) {
        Log(L"CreateFileMapping 失败: %lu", GetLastError());
        return false;
    }

    g_sharedView = MapViewOfFile(g_sharedMapping, FILE_MAP_WRITE, 0, 0, total);
    if (!g_sharedView) {
        Log(L"MapViewOfFile 失败: %lu", GetLastError());
        CloseHandle(g_sharedMapping);
        g_sharedMapping = nullptr;
        return false;
    }

    // 初始化头部：暂无有效数据
    Dx11CaptureShared* hdr = (Dx11CaptureShared*)g_sharedView;
    hdr->magic = kDx11SharedMagic;
    hdr->version = kDx11SharedVersion;
    hdr->sequence = 0;
    hdr->status = 1;
    hdr->width = hdr->height = hdr->channels = hdr->dataSize = 0;

    Log(L"共享内存已创建: %ls (容量=%llu 字节)", CaptureSharedName().c_str(), (unsigned long long)total);
    return true;
}

// 把后备缓冲区的原始 BGRA 像素写入共享内存，供 script 进程直接读取。
// 仅在渲染线程调用（复用 immediate context 是安全的）。
static bool SaveTextureToSharedMemory(ID3D11Texture2D* src) {
    if (!src || !g_device || !g_context) return false;

    D3D11_TEXTURE2D_DESC desc;
    src->GetDesc(&desc);
    if (desc.Width == 0 || desc.Height == 0) return false;
    if (desc.Width > kDx11SharedMaxW || desc.Height > kDx11SharedMaxH) {
        Log(L"共享内存: 分辨率 %ux%u 超过上限 %ux%u", desc.Width, desc.Height,
            kDx11SharedMaxW, kDx11SharedMaxH);
        return false;
    }

    if (!EnsureSharedMemory()) return false;

    D3D11_TEXTURE2D_DESC staging = desc;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.BindFlags = 0;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging.MiscFlags = 0;

    ComPtr<ID3D11Texture2D> copy;
    HRESULT hr = g_device->CreateTexture2D(&staging, nullptr, &copy);
    if (FAILED(hr)) {
        Log(L"共享内存: CreateTexture2D staging 失败: 0x%08x", hr);
        return false;
    }

    g_context->CopyResource(copy.Get(), src);

    D3D11_MAPPED_SUBRESOURCE mapped;
    hr = g_context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        Log(L"共享内存: Map 失败: 0x%08x", hr);
        return false;
    }

    Dx11CaptureShared* hdr = (Dx11CaptureShared*)g_sharedView;
    BYTE* dst = (BYTE*)g_sharedView + sizeof(Dx11CaptureShared);
    const UINT rowBytes = desc.Width * 4;

    // 逐行拷贝，去除 RowPitch 的行内 padding，得到紧密排列的 BGRA 数据。
    for (UINT y = 0; y < desc.Height; y++) {
        memcpy(dst + (size_t)y * rowBytes,
               (BYTE*)mapped.pData + (size_t)y * mapped.RowPitch, rowBytes);
    }

    g_context->Unmap(copy.Get(), 0);

    // 先写数据再更新头部，最后自增 sequence 作为“可用”标记。
    hdr->status = 0;
    hdr->width = desc.Width;
    hdr->height = desc.Height;
    hdr->channels = 4;
    hdr->dataSize = rowBytes * desc.Height;
    hdr->sequence += 1;

    // 通知读端新帧就绪：script 进程等待此事件，替代 2ms 轮询序号
    if (g_crossProcessReadyEvent) {
        SetEvent(g_crossProcessReadyEvent);
    }

    // 不逐帧记日志：本函数每帧被调用，而 Log 每条都要开文件+flush+关文件，
    // 会造成 dx11_log.txt 快速膨胀与无谓 I/O。失败路径（分辨率超限、创建
    // staging 失败等）均已各自记录日志，此处静默成功即可。
    return true;
}

static bool SaveTextureToPngWithManualSwap(ID3D11Texture2D* src, const std::wstring& path) {
    if (!src || !g_device || !g_context)
        return false;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool shouldUninit = SUCCEEDED(hr) || hr == S_FALSE;

    D3D11_TEXTURE2D_DESC desc;
    src->GetDesc(&desc);

    // 创建 staging 纹理
    D3D11_TEXTURE2D_DESC staging = desc;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.BindFlags = 0;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging.MiscFlags = 0;

    ComPtr<ID3D11Texture2D> copy;
    hr = g_device->CreateTexture2D(&staging, nullptr, &copy);
    if (FAILED(hr)) {
        Log(L"CreateTexture2D staging 失败: 0x%08x", hr);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    // 关键修复：在渲染间隙进行复制，避免干扰正常渲染
    g_context->CopyResource(copy.Get(), src);

    D3D11_MAPPED_SUBRESOURCE mapped;
    hr = g_context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        Log(L"Map 失败: 0x%08x", hr);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    // 使用栈上数组替代动态分配，提高性能
    const size_t bufferSize = mapped.RowPitch * desc.Height;
    std::vector<BYTE> tempBuffer(bufferSize);

    // 手动交换R和B通道
    for (UINT y = 0; y < desc.Height; y++) {
        BYTE* srcRow = (BYTE*)mapped.pData + y * mapped.RowPitch;
        BYTE* dstRow = tempBuffer.data() + y * mapped.RowPitch;

        for (UINT x = 0; x < desc.Width; x++) {
            BYTE* srcPixel = srcRow + x * 4; // BGRA
            BYTE* dstPixel = dstRow + x * 4; // RGBA

            // 交换R和B通道
            dstPixel[0] = srcPixel[2]; // R
            dstPixel[1] = srcPixel[1]; // G
            dstPixel[2] = srcPixel[0]; // B
            dstPixel[3] = srcPixel[3]; // A
        }
    }

    // 初始化 WIC
    ComPtr<IWICImagingFactory> factory;
    hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        Log(L"CoCreateInstance WIC 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (FAILED(hr)) {
        Log(L"WIC CreateStream 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) {
        Log(L"Stream InitializeFromFilename 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) {
        Log(L"CreateEncoder 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        Log(L"Encoder Initialize 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(&frame, &props);
    if (FAILED(hr)) {
        Log(L"CreateNewFrame 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    hr = frame->Initialize(props.Get());
    if (FAILED(hr)) {
        Log(L"Frame Initialize 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    hr = frame->SetSize(desc.Width, desc.Height);
    if (FAILED(hr)) {
        Log(L"SetSize 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    // 使用RGBA格式
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppRGBA;
    hr = frame->SetPixelFormat(&pf);
    if (FAILED(hr)) {
        Log(L"SetPixelFormat 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    // 写入交换后的数据
    hr = frame->WritePixels(desc.Height, mapped.RowPitch, mapped.RowPitch * desc.Height, tempBuffer.data());
    if (FAILED(hr)) {
        Log(L"WritePixels 失败: 0x%08x", hr);
        g_context->Unmap(copy.Get(), 0);
        if (shouldUninit) CoUninitialize();
        return false;
    }

    frame->Commit();
    encoder->Commit();
    g_context->Unmap(copy.Get(), 0);

    if (shouldUninit) CoUninitialize();
    Log(L"后备缓冲区格式 = %u, 手动交换 BGR->RGB", desc.Format);
    Log(L"已保存 PNG: %ls (宽x高=%u x %u)", path.c_str(), desc.Width, desc.Height);
    return true;
}

// 改进的CaptureFrame函数 - 整合了两个版本的功能
extern "C" __declspec(dllexport) DWORD CaptureFrame(const wchar_t* savePath) {
    ApiCallGuard apiGuard;
    if (!savePath) {
        Log(L"CaptureFrame 被调用，路径为 null");
        return 0;
    }

    Log(L"CaptureFrame 被调用，路径=%ls", savePath);

    // 等待初始化完成（减少等待时间）；钩子停止时立即放弃，便于
    // StopHookAndCleanup 快速排空在途调用。
    const int maxWaitMs = 1000; // 从2000ms减少到1000ms
    const int waitInterval = 10;
    int waited = 0;

    while (!IsHookInitialized() && !g_hookStopped.load() && waited < maxWaitMs / waitInterval) {
        Sleep(waitInterval);
        waited++;
    }

    if (g_hookStopped.load() || !IsHookInitialized()) {
        Log(L"钩子未就绪或已停止 (waited=%d ms, stopped=%d)",
            waited * waitInterval, (int)g_hookStopped.load());
        return 0;
    }

    if (!g_captureDoneEvent) {
        Log(L"截图事件未创建，无法请求截图");
        return 0;
    }

    // 持久化开关：script 侧若不需要 PNG 落盘，会把路径参数传为空或哨兵
    // "__NO_FILE__"。此时只写共享内存，不写文件。
    std::wstring incoming = savePath;
    bool persist = !(incoming.empty() || incoming == L"__NO_FILE__");

    // 关键修复：不在本(远程)线程直接使用 D3D immediate context。
    // 将请求投递给渲染线程 (hkPresent) 执行，然后在此等待结果。
    // 这样所有对 immediate context 的访问都发生在同一个(渲染)线程上，
    // 避免与游戏渲染竞争导致 GPU 命令流损坏、驱动崩溃与全屏花屏。
    EnterCriticalSection(&g_deviceCs);
    g_capturePath = persist ? incoming : std::wstring();
    LeaveCriticalSection(&g_deviceCs);
    g_capturePersist.store(persist);

    ResetEvent(g_captureDoneEvent);
    g_captureResult.store(0);
    g_captureRequested.store(true);

    // 等待渲染线程完成截图。Present 通常每秒调用数十次，2 秒超时足够宽松；
    // 若游戏长时间不出帧则超时返回失败，绝不阻塞卸载。
    DWORD wr = WaitForSingleObject(g_captureDoneEvent, 2000);
    if (wr != WAIT_OBJECT_0) {
        g_captureRequested.store(false); // 撤销未被处理的请求
        Log(L"CaptureFrame 等待渲染线程超时 (wr=%lu)", wr);
        return 0;
    }

    int r = g_captureResult.load();
    Log(L"CaptureFrame 结果=%d", r);
    return r;
}

// Present hook implementation
HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags) {
    // 先登记“正在钩子内执行”，再检查停止标志（两者均为顺序一致原子操作）：
    // 与 StopHookAndCleanup 中“先置停止标志、禁用钩子后等计数归零”配对，
    // 保证任何交错下停止线程都能观测到本线程，不会在渲染线程仍在 DLL
    // 代码内执行时卸载模块。
    g_inHookCount.fetch_add(1);

    // 如果已经停止，直接透传原始函数，尽快离开 DLL 代码
    if (g_hookStopped.load()) {
        HRESULT hr = g_originalPresent(pSwapChain, SyncInterval, Flags);
        g_inHookCount.fetch_sub(1);
        return hr;
    }

    // 关键修复：只在必要时更新交换链指针
    static IDXGISwapChain* lastKnownSwapChain = nullptr;
    IDXGISwapChain* currentSwap = g_swap.load();

    if (currentSwap != pSwapChain) {
        // 使用compare_exchange确保原子更新
        if (g_swap.compare_exchange_strong(currentSwap, pSwapChain)) {
            if (lastKnownSwapChain != pSwapChain) {
                Log(L"交换链更新: %p -> %p", lastKnownSwapChain, pSwapChain);
                lastKnownSwapChain = pSwapChain;
            }
        }
    }

    // 只在第一次调用或设备丢失时初始化
    if (!g_initialized.load()) {
        // 使用原子操作确保只初始化一次
        static std::atomic<bool> initializing{false};
        if (!initializing.exchange(true)) {
            Log(L"正在初始化钩子...");

            HRESULT hr = pSwapChain->GetDevice(__uuidof(ID3D11Device), (void**)&g_device);
            if (SUCCEEDED(hr) && g_device) {
                g_device->GetImmediateContext(&g_context);
                if (g_context) {
                    g_initialized.store(true);
                    Log(L"钩子初始化成功 - 设备=%p, 上下文=%p", g_device, g_context);
                    // 记录输出窗口与后备缓冲区尺寸，供点击工作线程使用
                    DXGI_SWAP_CHAIN_DESC scd = {};
                    if (SUCCEEDED(pSwapChain->GetDesc(&scd))) {
                        g_outputHwnd.store(scd.OutputWindow);
                        g_backBufferW.store(scd.BufferDesc.Width);
                        g_backBufferH.store(scd.BufferDesc.Height);
                        Log(L"输出窗口=%p 后备缓冲区=%ux%u", scd.OutputWindow, scd.BufferDesc.Width, scd.BufferDesc.Height);
                    }
                } else {
                    Log(L"GetImmediateContext 失败");
                    g_device->Release();
                    g_device = nullptr;
                }
            } else {
                Log(L"在 hkPresent 中 GetDevice 失败: 0x%08x", hr);
            }
            initializing.store(false);
        }
    }

    // 检查跨进程截图请求事件（非阻塞）：script 进程通过 SetEvent 发出截图请求，
    // 此处仅写入共享内存（不做 PNG 落盘），适用于高频截图场景。
    if (g_initialized.load() && g_crossProcessRequestEvent &&
        WaitForSingleObject(g_crossProcessRequestEvent, 0) == WAIT_OBJECT_0) {
        // 事件已触发（auto-reset 会自动重置），执行截图写入共享内存
        if (pSwapChain == g_swap.load()) {
            EnterCriticalSection(&g_deviceCs);
            if (g_device && g_context) {
                ComPtr<ID3D11Texture2D> back;
                HRESULT hr = pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back);
                if (SUCCEEDED(hr) && back) {
                    SaveTextureToSharedMemory(back.Get());
                }
            }
            LeaveCriticalSection(&g_deviceCs);
        }
    }

    // 在渲染线程上处理待执行的截图请求（来自 CaptureFrame 远程调用）。
    // 此时后备缓冲区已渲染完成、尚未 Present，且所有 D3D 操作都在拥有 context
    // 的渲染线程上进行，从根本上避免了跨线程使用 immediate context 造成的
    // GPU 命令流损坏(花屏)。
    if (g_initialized.load() && g_captureRequested.load()) {
        std::wstring path;
        EnterCriticalSection(&g_deviceCs);
        path = g_capturePath;
        LeaveCriticalSection(&g_deviceCs);
        bool persist = g_capturePersist.load();

        int result = 0;
        if (pSwapChain == g_swap.load()) {
            EnterCriticalSection(&g_deviceCs);
            if (g_device && g_context) {
                ComPtr<ID3D11Texture2D> back;
                HRESULT hr = pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back);
                if (SUCCEEDED(hr) && back) {
                    // 主路径：把原始像素写入共享内存供 script 直接读取。
                    bool sharedOk = SaveTextureToSharedMemory(back.Get());
                    // 可选：按开关额外持久化为 PNG。
                    if (persist && !path.empty()) {
                        if (!SaveTextureToPngWithManualSwap(back.Get(), path)) {
                            Log(L"PNG 持久化失败: %ls", path.c_str());
                        }
                    }
                    result = sharedOk ? 1 : 0;
                } else {
                    Log(L"GetBuffer 失败: 0x%08x", hr);
                }
            }
            LeaveCriticalSection(&g_deviceCs);
        }

        g_captureResult.store(result);
        g_captureRequested.store(false);
        if (g_captureDoneEvent) SetEvent(g_captureDoneEvent);
    }

    // 调用原始函数，返回前登记退出：递减后本函数仅剩返回指令，
    // StopHookAndCleanup 的收尾余量（Sleep(50)）覆盖该窗口
    HRESULT hr = g_originalPresent(pSwapChain, SyncInterval, Flags);
    g_inHookCount.fetch_sub(1);
    return hr;
}

// 向输出窗口投递一次左键点击（客户区坐标）。
// 在游戏进程内部 PostMessage，不依赖前台焦点，适合 Unity 后台运行。
static void PostClickToWindow(HWND hwnd, int x, int y) {
    if (!hwnd) return;
    LPARAM lp = MAKELONG(x, y);
    PostMessageW(hwnd, WM_MOUSEMOVE, 0, lp);
    Sleep(30);
    PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    Sleep(40);
    PostMessageW(hwnd, WM_LBUTTONUP, 0, lp);
    Log(L"PostClickToWindow hwnd=%p (%d,%d)", hwnd, x, y);
}

// 简易随机数（xorshift32）：滑动抖动/随机漫步用，无需 CRT。
static uint32_t SwipeRand(uint32_t& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

static int SwipeRandRange(uint32_t& state, int minV, int maxV) {
    if (maxV <= minV) return minV;
    return minV + (int)(SwipeRand(state) % (uint32_t)(maxV - minV + 1));
}

// 生成滑动轨迹点（客户区坐标）：与 script 侧约定相同的四种轨迹类型。
// 首点为起点，末点恒为终点。
static std::vector<POINT> GenerateSwipeTrajectory(POINT start, POINT end,
                                                  uint32_t trajectory, int steps) {
    std::vector<POINT> pts;
    if (steps < 2) steps = 2;

    auto pushPoint = [&pts](int x, int y) { pts.push_back({x, y}); };

    switch (trajectory) {
    case kSwipeTrajectoryBezier: {
        // 三次贝塞尔：控制点仿照 script 侧 MouseSimulator 的取法
        POINT c1 = { start.x + (end.x - start.x) / 3,
                     start.y - (end.y - start.y) / 4 };
        POINT c2 = { start.x + 2 * (end.x - start.x) / 3,
                     end.y + (end.y - start.y) / 4 };
        for (int i = 0; i <= steps; ++i) {
            const float t = (float)i / steps;
            const float u = 1.0f - t;
            const int x = (int)(u*u*u*start.x + 3*u*u*t*c1.x + 3*u*t*t*c2.x + t*t*t*end.x);
            const int y = (int)(u*u*u*start.y + 3*u*u*t*c1.y + 3*u*t*t*c2.y + t*t*t*end.y);
            pushPoint(x, y);
        }
        break;
    }
    case kSwipeTrajectorySCurve: {
        for (int i = 0; i <= steps; ++i) {
            const float t = (float)i / steps;
            const float s = sinf(t * 3.14159f);
            pushPoint(start.x + (int)(t * (end.x - start.x)),
                      start.y + (int)(s * 30 + t * (end.y - start.y)));
        }
        break;
    }
    case kSwipeTrajectoryRandomWalk: {
        uint32_t seed = GetTickCount();
        seed ^= seed << 16; // 避免种子过小的低熵情况
        pushPoint(start.x, start.y);
        const int totalSteps = steps * 2;
        for (int i = 1; i < totalSteps; ++i) {
            const float progress = (float)i / totalSteps;
            pushPoint(start.x + (int)(progress * (end.x - start.x)) + SwipeRandRange(seed, -10, 10),
                      start.y + (int)(progress * (end.y - start.y)) + SwipeRandRange(seed, -10, 10));
        }
        pushPoint(end.x, end.y);
        break;
    }
    case kSwipeTrajectoryLinear:
    default: {
        for (int i = 0; i <= steps; ++i) {
            const float t = (float)i / steps;
            pushPoint(start.x + (int)(t * (end.x - start.x)),
                      start.y + (int)(t * (end.y - start.y)));
        }
        break;
    }
    }
    return pts;
}

// 向输出窗口投递一次左键按下滑动（客户区坐标）：
// 移到起点 → 按下并短暂停留 → 沿轨迹按时长均分间隔移动 → 终点抬起。
// 按下期间 WM_MOUSEMOVE 的 wParam 必须携带 MK_LBUTTON，否则收不到拖动手势语义。
static void PostSwipeToWindow(HWND hwnd, int x1, int y1, int x2, int y2,
                              uint32_t trajectory, uint32_t durationMs) {
    if (!hwnd) return;
    if (durationMs == 0) durationMs = 500;
    if (durationMs > 30000) durationMs = 30000;

    // 未按下先把光标移到起点
    PostMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELONG(x1, y1));
    Sleep(30);

    // 在起点按下左键并短暂停留：停留过短会被判定为点击而非拖动手势
    PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELONG(x1, y1));
    Sleep(100);

    // 按步进间隔估算轨迹点数，时长均分到每个移动点
    const int steps = (int)(durationMs / 15) > 8 ? (int)(durationMs / 15) : 8;
    std::vector<POINT> pts = GenerateSwipeTrajectory({x1, y1}, {x2, y2}, trajectory, steps);
    if (pts.size() > 1) {
        pts.erase(pts.begin()); // 首点与按下位置重复，跳过
    }

    const int perMove = pts.empty() ? (int)durationMs : (int)(durationMs / pts.size());
    for (const POINT& pt : pts) {
        PostMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELONG(pt.x, pt.y));
        Sleep(perMove > 1 ? perMove : 1);
    }

    PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELONG(x2, y2));
    Log(L"PostSwipeToWindow hwnd=%p (%d,%d)->(%d,%d) traj=%u dur=%ums",
        hwnd, x1, y1, x2, y2, trajectory, durationMs);
}

// 点击工作线程
static DWORD WINAPI ClickWorkerThread(LPVOID) {
    Log(L"点击工作线程已启动");
    for (;;) {
        if (g_clickThreadStop.load()) break;
        DWORD wr = WaitForSingleObject(g_clickRequestEvent, 200);
        if (wr == WAIT_TIMEOUT) continue;
        if (g_clickThreadStop.load()) break;
        if (wr != WAIT_OBJECT_0) { Sleep(10); continue; }

        int x = 0, y = 0, x2 = 0, y2 = 0;
        uint32_t trajectory = 0, durationMs = 0;
        uint32_t seq = 0;
        bool valid = false;
        EnterCriticalSection(&g_clickCs);
        if (g_clickSharedView) {
            Dx11ClickCommand* cmd = (Dx11ClickCommand*)g_clickSharedView;
            if (cmd->magic == kClickMagic && cmd->version == kClickVersion) {
                x = cmd->x;
                y = cmd->y;
                x2 = cmd->x2;
                y2 = cmd->y2;
                trajectory = cmd->trajectory;
                durationMs = cmd->durationMs;
                seq = cmd->sequence;
                valid = true;
            }
        }
        LeaveCriticalSection(&g_clickCs);

        if (!valid) {
            Log(L"点击请求但共享内存无效（版本不匹配或已损坏），跳过");
            continue;
        }

        HWND hwnd = g_outputHwnd.load();
        if (hwnd) {
            const bool isSwipe = (x2 != x || y2 != y) && durationMs > 0;
            if (isSwipe) {
                PostSwipeToWindow(hwnd, x, y, x2, y2, trajectory, durationMs);
            } else {
                PostClickToWindow(hwnd, x, y);
            }
        } else {
            Log(L"点击请求但输出窗口尚未就绪，跳过 (seq=%u)", seq);
        }

        // 标记完成，供 InjectClick / script 端轮询确认
        EnterCriticalSection(&g_clickCs);
        if (g_clickSharedView) {
            ((Dx11ClickCommand*)g_clickSharedView)->doneSeq = seq;
        }
        LeaveCriticalSection(&g_clickCs);
    }
    Log(L"点击工作线程退出");
    return 0;
}

// 导出接口共用的核心：把一条点击/滑动命令写入共享内存并唤醒工作线程，
// 轮询 doneSeq 确认执行完成。滑动时 doneSeq 在整个手势投递完成后才置位，
// 故确认超时按 durationMs 放宽。
static DWORD InjectClickCore(int x, int y, int x2, int y2,
                             uint32_t trajectory, uint32_t durationMs, const wchar_t* tag) {
    // 等待钩子初始化与输出窗口就绪
    for (int i = 0; i < 100; ++i) {
        if (g_hookStopped.load()) { Log(L"%s: 钩子已停止", tag); return 0; }
        if (IsHookInitialized() && g_outputHwnd.load()) break;
        Sleep(10);
    }
    if (!IsHookInitialized() || !g_outputHwnd.load()) {
        Log(L"%s: 钩子/输出窗口未就绪", tag);
        return 0;
    }
    if (!g_clickCsInited || !g_clickSharedView || !g_clickRequestEvent) {
        Log(L"%s: 点击共享内存/事件未就绪", tag);
        return 0;
    }

    uint32_t mySeq = 0;
    EnterCriticalSection(&g_clickCs);
    {
        Dx11ClickCommand* cmd = (Dx11ClickCommand*)g_clickSharedView;
        cmd->magic = kClickMagic;
        cmd->version = kClickVersion;
        cmd->x = x;
        cmd->y = y;
        cmd->x2 = x2;
        cmd->y2 = y2;
        cmd->trajectory = trajectory;
        cmd->durationMs = durationMs;
        cmd->sequence += 1;
        mySeq = cmd->sequence;
        cmd->doneSeq = 0;
    }
    LeaveCriticalSection(&g_clickCs);

    SetEvent(g_clickRequestEvent);

    // 等待工作线程完成投递：单击约 1 秒；滑动为整个手势时长 + 3 秒余量
    const bool isSwipe = (x2 != x || y2 != y) && durationMs > 0;
    const int waitMs = isSwipe ? (int)durationMs + 3000 : 1000;
    for (int elapsed = 0; elapsed < waitMs; elapsed += 10) {
        if (g_hookStopped.load()) break;
        Sleep(10);
        EnterCriticalSection(&g_clickCs);
        const uint32_t ds = g_clickSharedView
            ? ((Dx11ClickCommand*)g_clickSharedView)->doneSeq : 0;
        LeaveCriticalSection(&g_clickCs);
        if (ds == mySeq) {
            Log(L"%s 完成 seq=%u", tag, mySeq);
            return 1;
        }
    }
    Log(L"%s 超时未确认 seq=%u", tag, mySeq);
    return 0;
}

// 导出接口：在指定坐标执行一次左键点击
extern "C" __declspec(dllexport) DWORD InjectClick(LPARAM packedXY) {
    ApiCallGuard apiGuard;
    const int x = (int)(LONG)(uint32_t)(packedXY & 0xFFFFFFFFu);
    const int y = (int)(LONG)(uint32_t)((packedXY >> 32) & 0xFFFFFFFFu);
    Log(L"InjectClick 被调用 x=%d y=%d", x, y);
    return InjectClickCore(x, y, x, y, 0, 0, L"InjectClick");
}

// 导出接口：执行一次左键按下滑动。注入器经 CreateRemoteThread 传入远程内存
// 指针，指向 SwipeParams 结构（与注入器侧布局一致）。
struct Dx11SwipeParams {
    int32_t  x1;
    int32_t  y1;
    int32_t  x2;
    int32_t  y2;
    uint32_t trajectory; // 见 kSwipeTrajectory* 常量
    uint32_t durationMs;
};

extern "C" __declspec(dllexport) DWORD InjectSwipe(const void* remoteParams) {
    ApiCallGuard apiGuard;
    Dx11SwipeParams p = {};
    if (remoteParams) {
        // 远程指针由注入器 VirtualAllocEx 写入，读前校验可读性
        //（MinGW 无 __try/__except，不能用 SEH 守护）
        if (IsBadReadPtr(remoteParams, sizeof(Dx11SwipeParams))) {
            Log(L"InjectSwipe: 参数内存不可读 (0x%p)", remoteParams);
            return 0;
        }
        p = *static_cast<const Dx11SwipeParams*>(remoteParams);
    }
    Log(L"InjectSwipe 被调用 (%d,%d)->(%d,%d) traj=%u dur=%ums",
        p.x1, p.y1, p.x2, p.y2, p.trajectory, p.durationMs);
    return InjectClickCore(p.x1, p.y1, p.x2, p.y2,
                           p.trajectory, p.durationMs, L"InjectSwipe");
}

static bool HookPresent() {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 16;
    sd.BufferDesc.Height = 16;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = GetForegroundWindow();
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swap = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &sd, &swap, &device, nullptr, &context);
    if (FAILED(hr) || !swap) {
        Log(L"CreateDeviceAndSwapChain 失败: 0x%08x", hr);
        if (device) device->Release();
        if (context) context->Release();
        return false;
    }

    void** vtbl = *(void***)swap;
    void* pPresent = vtbl[8]; // Present

    if (MH_Initialize() != MH_OK) {
        Log(L"MinHook MH_Initialize 失败");
        swap->Release(); device->Release(); context->Release();
        return false;
    }

    // Create hook using void* casts to satisfy MinHook prototype
    if (MH_CreateHook(pPresent, reinterpret_cast<void*>(hkPresent), reinterpret_cast<void**>(&g_originalPresent)) != MH_OK) {
        Log(L"MH_CreateHook 失败");
        MH_Uninitialize();
        swap->Release(); device->Release(); context->Release();
        return false;
    }

    if (MH_EnableHook(pPresent) != MH_OK) {
        Log(L"MH_EnableHook 失败");
        MH_RemoveHook(pPresent);
        MH_Uninitialize();
        swap->Release(); device->Release(); context->Release();
        return false;
    }

    Log(L"Present 钩子已安装");
    swap->Release(); device->Release(); context->Release();
    return true;
}

DWORD WINAPI InitThread(LPVOID) {
    // g_hookThread 已在 DllMain 中保存为 CreateThread 返回的真实句柄，
    // 供 StopHookAndCleanup 等待本线程退出（原实现误存 GetCurrentThread()
    // 伪句柄，无法用于跨线程等待/关闭）。
    // g_logCs 已在 DllMain 中经 InitLogSystem 初始化，切勿重复 InitializeCriticalSection。
    Log(L"DLL 已附加，启动钩子线程");

    // 检查是否已经被要求停止
    if (g_hookStopped.load()) {
        Log(L"钩子已标记为停止，跳过初始化");
        return 0;
    }

    HookPresent();
    return 0;
}

// 修改DllMain保存模块句柄
BOOL WINAPI DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);

        g_hookStopped.store(false);
        g_cleanupInProgress.store(false);
        g_selfUnloading = false;

        InitLogSystem();

        // 初始化保护 D3D context 的临界区与截图完成事件（手动重置）。
        if (!g_deviceCsInited) {
            InitializeCriticalSection(&g_deviceCs);
            g_deviceCsInited = true;
        }
        if (!g_captureDoneEvent) {
            g_captureDoneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }
        // 创建跨进程截图请求事件（auto-reset），允许 script 进程直接 SetEvent
        // 而无需启动 remote_capture_call.exe 进程。
        if (!g_crossProcessRequestEvent) {
            g_crossProcessRequestEvent = CreateEventW(nullptr, FALSE, FALSE, CaptureRequestEventName().c_str());
            if (g_crossProcessRequestEvent) {
                Log(L"跨进程截图请求事件已创建: %ls", CaptureRequestEventName().c_str());
            }
        }
        // 创建跨进程“新帧就绪”事件（auto-reset），script 进程等待此事件读取新帧，
        // 替代轮询共享内存序号。旧版 script 进程不打开它，行为不受影响。
        if (!g_crossProcessReadyEvent) {
            g_crossProcessReadyEvent = CreateEventW(nullptr, FALSE, FALSE, CaptureReadyEventName().c_str());
            if (g_crossProcessReadyEvent) {
                Log(L"跨进程新帧就绪事件已创建: %ls", CaptureReadyEventName().c_str());
            }
        }
        g_captureRequested.store(false);

        // === 初始化坐标点击子系统 ===
        if (!g_clickCsInited) {
            InitializeCriticalSection(&g_clickCs);
            g_clickCsInited = true;
        }
        if (!g_clickSharedMapping) {
            g_clickSharedMapping = CreateFileMappingW(
                INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                0, sizeof(Dx11ClickCommand), ClickSharedName().c_str());
            if (g_clickSharedMapping) {
                g_clickSharedView = MapViewOfFile(g_clickSharedMapping,
                    FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Dx11ClickCommand));
                if (g_clickSharedView) {
                    Dx11ClickCommand* cmd = (Dx11ClickCommand*)g_clickSharedView;
                    cmd->magic = kClickMagic;
                    cmd->version = kClickVersion;
                    cmd->sequence = 0;
                    cmd->doneSeq = 0;
                    cmd->x = cmd->y = 0;
                    Log(L"点击共享内存已创建: %ls", ClickSharedName().c_str());
                }
            }
        }
        if (!g_clickRequestEvent) {
            g_clickRequestEvent = CreateEventW(nullptr, FALSE, FALSE, ClickRequestEventName().c_str());
            if (g_clickRequestEvent) {
                Log(L"点击请求事件已创建: %ls", ClickRequestEventName().c_str());
            }
        }
        if (!g_clickThread) {
            g_clickThreadStop.store(false);
            g_clickThread = CreateThread(nullptr, 0, ClickWorkerThread, nullptr, 0, nullptr);
        }

        // === 初始化百鬼夜行实体扫描子系统 ===
        g_entityThreadStop.store(false);
        if (!EnsureEntityShared()) {
            Log(L"实体扫描共享内存创建失败（扫描线程内会重试）");
        }
        if (!g_entityThread) {
            g_entityThread = CreateThread(nullptr, 0, EntityScanWorkerThread,
                nullptr, 0, nullptr);
            if (g_entityThread) Log(L"实体扫描线程已启动");
        }

        // 保存真实句柄：StopHookAndCleanup 需等待本线程退出，避免
        // HookPresent 安装钩子与停止清理并发操作 MinHook 内部状态。
        if (!g_hookThread) {
            g_hookThread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        Log(L"DLL 正在分离 - selfUnloading=%d", g_selfUnloading);
        if (!g_selfUnloading && !g_hookStopped.load()) {
            Log(L"在 DLL 分离时紧急清理");
            MH_DisableHook(MH_ALL_HOOKS);
        }
        // 实体扫描线程置停（DETACH 时无法等待，靠标志尽快退出）
        g_entityThreadStop.store(true);
        Log(L"DLL 分离成功");
    }
    return TRUE;
}