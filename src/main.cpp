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

// 百鬼实时状态：与主项目 src/game/capture/Dx11CaptureShared.h 里的布局必须逐字节一致
#define GW_LIVE_MAGIC      0x474C4956u
#define GW_LIVE_VERSION    1u
#define GW_LIVE_TARGET_CAP 64
#define GW_LIVE_ITEM_CAP   16
#define GW_LIVE_REWARD_CAP 32

#pragma pack(push, 4)
struct GwLiveTarget {
    uint32_t heroId;
    float    prog;
    float    age;
    float    mul;
    float    rx;
};
struct GwLiveItem {
    float    x;
    float    y;
    char     type[16];
};
struct GwLiveShared {
    uint32_t magic;
    uint32_t version;
    uint32_t sequence;
    uint32_t targetCount;
    uint32_t itemCount;
    uint32_t walk;
    uint32_t born;
    uint32_t alive;
    uint32_t hit;
    uint32_t throwN;
    uint32_t bean;
    uint32_t rewardCount;
    uint32_t reserved;
    GwLiveTarget targets[GW_LIVE_TARGET_CAP];
    GwLiveItem   items[GW_LIVE_ITEM_CAP];
    uint32_t     rewardIds[GW_LIVE_REWARD_CAP];
};
#pragma pack(pop)

static void Log(const wchar_t* fmt, ...);   // 前置声明（正式定义在文件后段）

// 百鬼夜行实时状态（Python 侧写，主项目读）
static const std::wstring& GwLiveName() {
    static const std::wstring name = MakePidScopedName(L"OnmyojiGwLive");
    return name;
}
static HANDLE g_gwLiveMapping = nullptr;
static GwLiveShared* g_gwLiveView = nullptr;

static bool EnsureGwLiveShared() {
    if (g_gwLiveView) return true;
    Log(L"GwLive: 开始创建 total=%u", (unsigned)sizeof(GwLiveShared));
    const size_t total = sizeof(GwLiveShared);
    g_gwLiveMapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        0, (DWORD)total, GwLiveName().c_str());
    if (!g_gwLiveMapping) {
        Log(L"百鬼共享内存 CreateFileMapping 失败: %lu", GetLastError());
        return false;
    }
    g_gwLiveView = (GwLiveShared*)MapViewOfFile(g_gwLiveMapping,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, total);
    if (!g_gwLiveView) {
        Log(L"百鬼共享内存 MapViewOfFile 失败: %lu", GetLastError());
        CloseHandle(g_gwLiveMapping);
        g_gwLiveMapping = nullptr;
        return false;
    }
    memset(g_gwLiveView, 0, total);
    g_gwLiveView->magic = GW_LIVE_MAGIC;
    g_gwLiveView->version = GW_LIVE_VERSION;
    Log(L"百鬼共享内存已创建: %s (%u 字节)", GwLiveName().c_str(), (unsigned)total);
    return true;
}

// ============================================================================
// 六道之门浮岛（按需扫描，非实时）：qtTest 写 requestId 请求一次扫描，
// DLL 侧 Python 脚本扫完后把结果写回共享内存（x/y/图片名），并抬 servedId。
// 与主项目 src/game/capture/Dx11CaptureShared.h 里的 LiudaoShared 必须逐字节一致。
// ============================================================================
#define LD_SHARED_MAGIC    0x4C444953u   // 'LDIS'
#define LD_SHARED_VERSION  1u
#define LD_MAX_ISLANDS     8

#pragma pack(push, 4)
struct LiudaoIsland {
    float    x;
    float    y;
    float    z;         // 预留（3D 坐标 z，当前 0）
    uint32_t gid;       // 节点 gid（调试用）
    char     type[64];  // 图片名（UTF-8，如 ui_new/.../pic_liudao_yuedu_zhandou.png）
};
struct LiudaoShared {
    uint32_t magic;      // LD_SHARED_MAGIC
    uint32_t version;
    uint32_t requestId;  // qtTest 写：请求序号（每次读取 +1）
    uint32_t servedId;   // DLL 写：已完成的请求序号
    uint32_t sequence;   // 每次结果自增（seqlock 用）
    uint32_t count;      // 浮岛数量
    uint32_t status;     // 0=ok
    uint32_t reserved;
    LiudaoIsland islands[LD_MAX_ISLANDS];
};
#pragma pack(pop)

static const std::wstring& LiudaoSharedName() {
    static const std::wstring name = MakePidScopedName(L"OnmyojiLiudaoShared");
    return name;
}
static HANDLE g_liudaoMapping = nullptr;
static LiudaoShared* g_liudaoView = nullptr;

static bool EnsureLiudaoShared() {
    if (g_liudaoView) return true;
    const size_t total = sizeof(LiudaoShared);
    g_liudaoMapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        0, (DWORD)total, LiudaoSharedName().c_str());
    if (!g_liudaoMapping) {
        Log(L"六道共享内存 CreateFileMapping 失败: %lu", GetLastError());
        return false;
    }
    g_liudaoView = (LiudaoShared*)MapViewOfFile(g_liudaoMapping,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, total);
    if (!g_liudaoView) {
        Log(L"六道共享内存 MapViewOfFile 失败: %lu", GetLastError());
        CloseHandle(g_liudaoMapping);
        g_liudaoMapping = nullptr;
        return false;
    }
    memset(g_liudaoView, 0, total);
    g_liudaoView->magic = LD_SHARED_MAGIC;
    g_liudaoView->version = LD_SHARED_VERSION;
    Log(L"六道共享内存已创建: %s (%u 字节)", LiudaoSharedName().c_str(), (unsigned)total);
    return true;
}

// ============================================================================
// 六道之门技能等级（按需扫描，非实时）：qtTest 写 requestId 请求一次扫描，
// DLL 侧 Python 扫当前可见技能面板（img_icon + img_level/txt_des）写回 skillId/level。
// 与主项目 src/game/capture/Dx11CaptureShared.h 里的 LiudaoSkillShared 必须逐字节一致。
// ============================================================================
#define LS_SHARED_MAGIC    0x4C44534Bu   // 'LDSK'
#define LS_SHARED_VERSION  1u
#define LS_MAX_SKILLS      16

#pragma pack(push, 4)
struct LiudaoSkillEntry {
    uint32_t skillId;
    uint32_t level;
};
struct LiudaoSkillShared {
    uint32_t magic;      // LS_SHARED_MAGIC
    uint32_t version;
    uint32_t requestId;  // qtTest 写：请求序号（每次读取 +1）
    uint32_t servedId;   // DLL 写：已完成的请求序号
    uint32_t sequence;   // 每次结果自增（seqlock 用）
    uint32_t count;      // 技能数量
    uint32_t status;     // 0=ok
    uint32_t reserved;
    LiudaoSkillEntry skills[LS_MAX_SKILLS];
};
#pragma pack(pop)

static const std::wstring& LiudaoSkillSharedName() {
    static const std::wstring name = MakePidScopedName(L"OnmyojiLiudaoSkillShared");
    return name;
}
static HANDLE g_liudaoSkillMapping = nullptr;
static LiudaoSkillShared* g_liudaoSkillView = nullptr;

static bool EnsureLiudaoSkillShared() {
    if (g_liudaoSkillView) return true;
    const size_t total = sizeof(LiudaoSkillShared);
    g_liudaoSkillMapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        0, (DWORD)total, LiudaoSkillSharedName().c_str());
    if (!g_liudaoSkillMapping) {
        Log(L"六道技能共享内存 CreateFileMapping 失败: %lu", GetLastError());
        return false;
    }
    g_liudaoSkillView = (LiudaoSkillShared*)MapViewOfFile(g_liudaoSkillMapping,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, total);
    if (!g_liudaoSkillView) {
        Log(L"六道技能共享内存 MapViewOfFile 失败: %lu", GetLastError());
        CloseHandle(g_liudaoSkillMapping);
        g_liudaoSkillMapping = nullptr;
        return false;
    }
    memset(g_liudaoSkillView, 0, total);
    g_liudaoSkillView->magic = LS_SHARED_MAGIC;
    g_liudaoSkillView->version = LS_SHARED_VERSION;
    Log(L"六道技能共享内存已创建: %s (%u 字节)", LiudaoSkillSharedName().c_str(), (unsigned)total);
    return true;
}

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
extern "C" __declspec(dllexport) DWORD CaptureFrame(const wchar_t* savePath);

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
    auto errClear = reinterpret_cast<void (*)(void)>(GetProcAddress(exe, "PyErr_Clear"));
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

    // 直接调桥里的函数：局部变量不落进游戏 __main__ 的全局命名空间
    const std::string cmd = "_gw_probe(r\"" + outPath + "\")";
    const int st = gilEnsure ? gilEnsure() : 0;
    const int rc = run(cmd.c_str());
    if (rc != 0 && errClear) errClear();
    if (gilRelease && st) gilRelease(st);

    Log(L"Python: 探针执行 rc=%d，输出 %hs", rc, outPath.c_str());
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

static std::wstring ModuleFilePathW(HMODULE self, const wchar_t* name)
{
    wchar_t dllPath[MAX_PATH] = { 0 };
    GetModuleFileNameW(self, dllPath, MAX_PATH);
    std::wstring wdir(dllPath);
    const size_t slash = wdir.find_last_of(L"\\/");
    wdir = (slash == std::wstring::npos) ? std::wstring() : wdir.substr(0, slash + 1);
    return wdir + name;
}

static std::string ModuleFilePath(HMODULE self, const char* name)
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
    return dir + name;
}

static HANDLE g_gwWatchThread = nullptr;

// 连续采样线程：分块调用 _gw_auto（每块 30s），块间可响应停止，
// 保证 60s 的行走窗口内每 0.2s 都有一帧，不会漏掉实体生成。
static DWORD WINAPI GwWatchWorker(LPVOID)
{
    HMODULE exe = GetModuleHandleW(nullptr);
    auto run = reinterpret_cast<int (*)(const char*)>(GetProcAddress(exe, "PyRun_SimpleString"));
    auto gilEnsure = reinterpret_cast<int (*)(void)>(GetProcAddress(exe, "PyGILState_Ensure"));
    auto gilRelease = reinterpret_cast<void (*)(int)>(GetProcAddress(exe, "PyGILState_Release"));
    auto errClear = reinterpret_cast<void (*)(void)>(GetProcAddress(exe, "PyErr_Clear"));
    if (!run) return 0;

    const std::string out  = ModuleFilePath(g_hModule, "pyprobe_out.txt");
    const std::string stop = ModuleFilePath(g_hModule, "stop_watch.flag");
    DeleteFileA(stop.c_str());

    // 注入到真正开局可能隔几分钟，10 轮（300s）经常还没开走就跑完了。
    // 按 200 轮给足 100 分钟，停止仍靠 stop_watch.flag / 钩子卸载。
    for (int round = 0; round < 200; ++round) {
        if (g_entityThreadStop.load()) break;
        if (GetFileAttributesA(stop.c_str()) != INVALID_FILE_ATTRIBUTES) break;
        if (pyprobe::g_gwStatePath.empty()) break;
        char cmd[1024];
        snprintf(cmd, sizeof(cmd), "_gw_auto(r\"%s\", r\"%s\", 30, r\"%s\")",
                 out.c_str(), pyprobe::g_gwStatePath.c_str(), stop.c_str());
        const int st = gilEnsure ? gilEnsure() : 0;
        const int rc = run(cmd);
        if (rc != 0 && errClear) errClear();
        if (gilRelease && st) gilRelease(st);
        Log(L"Python: 连续采样块 %d rc=%d", round + 1, rc);
    }
    return 0;
}

static void EnsureGwBridge(HMODULE self)
{
    HMODULE exe = GetModuleHandleW(nullptr);
    auto run = reinterpret_cast<int (*)(const char*)>(GetProcAddress(exe, "PyRun_SimpleString"));
    auto gilEnsure = reinterpret_cast<int (*)(void)>(GetProcAddress(exe, "PyGILState_Ensure"));
    auto gilRelease = reinterpret_cast<void (*)(int)>(GetProcAddress(exe, "PyGILState_Release"));
    auto errClear = reinterpret_cast<void (*)(void)>(GetProcAddress(exe, "PyErr_Clear"));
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
_gw_tick = 0
_gw_seen = {}
_gw_sing = None
_gw_birth = {}
_gw_born_t = {}
_gw_first_f1 = {}   # 记录每个序号首次看到的浮点，用于判断它是速度还是进度
_gw_eff_born = {}   # 每个序号的出生「有效时间」：减速时有效时间走得慢

# --- 百鬼实时状态共享内存 -------------------------------------------------
# 走内存而不是写文件：省掉每 0.1s 三次 rename 的磁盘/杀软开销，
# 也让 targets/items/stats 来自同一帧。写入用 seqlock（写完才抬 sequence）。
import mmap as _mmap
import struct as _struct
import os as _os

_GWLIVE_BYTES = 52 + 64 * 20 + 16 * 24 + 32 * 4   # 1844
_gw_live = None


def _gwLiveOpen():
    global _gw_live
    if _gw_live is not None:
        return _gw_live
    try:
        _gw_live = _mmap.mmap(-1, _GWLIVE_BYTES,
                              tagname='OnmyojiGwLive_%d' % _os.getpid())
    except Exception:
        _gw_live = False
    return _gw_live


def _gwLiveWrite(tg, items, st):
    """tg: [(heroId, prog, age, mul)]  items: [(x, y, type)]
    st: (walk, born, alive, hit, throw, bean, rewardIds)"""
    m = _gwLiveOpen()
    if not m:
        return False
    try:
        seq = _gw_seen.get('lseq', 0) + 1
        _gw_seen['lseq'] = seq
        tg = tg[:64]
        items = items[:16]
        rw = list(st[6])[:32]
        m.seek(0)
        m.write(_struct.pack('<13I', 0x474C4956, 1, 0, len(tg), len(items),
                             st[0], st[1], st[2], st[3], st[4], st[5],
                             len(rw), 0))
        for t in tg:
            m.write(_struct.pack('<I4f', int(t[0]), float(t[1]), float(t[2]),
                                 float(t[3]), float(t[4]) if len(t) > 4 else 0.0))
        for _ in range(64 - len(tg)):
            m.write(_struct.pack('<20x'))
        for it in items:
            m.write(_struct.pack('<2f16s', float(it[0]), float(it[1]),
                                 str(it[2])[:15].encode('ascii')))
        for _ in range(16 - len(items)):
            m.write(_struct.pack('<24x'))
        for r in rw:
            try:
                m.write(_struct.pack('<I', int(str(r).split(':')[0])))
            except Exception:
                m.write(_struct.pack('<I', 0))
        for _ in range(32 - len(rw)):
            m.write(_struct.pack('<I', 0))
        # 数据写完再抬 sequence：读端前后各读一次比对，避免读到半帧
        m.seek(8)
        m.write(_struct.pack('<I', seq))
        return True
    except Exception as _e:
        _gw_seen['lwerr'] = str(_e)[:80]
        return False


def _gw_find():
    global _gw
    best = None
    bestn = -1
    for o in gc.get_objects():
        try:
            if 'GhostWalk' in type(o).__name__ and hasattr(o, 'FairGhostList'):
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
    global _gw, _gw_tick
    if _gw is not None:
        try:
            if len(getattr(_gw, 'FairGhostList', []) or []) == 0:
                _gw = None
        except Exception:
            _gw = None
    # 全堆扫描（9 万对象）代价高，最多每 10 秒一次，避免每秒拖慢游戏
    if _gw is None:
        _gw_tick += 1
        if _gw_tick >= 10:
            _gw_tick = 0
            _gw_find()
    if _gw is None:
        try:
            fh = open(path, 'w')
            fh.write('none')
            fh.close()
        except Exception:
            pass
        return 'none'
    try:
        g = list(getattr(_gw, 'GhostList', []) or [])
        f = list(getattr(_gw, 'FairGhostList', []) or [])
        bean = int(getattr(_gw, 'BeanNum', -1))
        idx = int(getattr(_gw, 'index', -1))
        choose = int(getattr(_gw, 'chooseIndex', -1))
        line = '%d|%d|%d|%d|%s|%s' % (idx, bean, choose, len(f),
                                       ','.join(str(x) for x in g),
                                       ','.join(str(x) for x in f))
        try:
            fh = open(path, 'w')
            fh.write(line)
            fh.close()
        except Exception:
            pass
        return line
    except Exception as e:
        return 'err ' + str(e)

def _vecnum(v):
    """把 vector 类型转成 (x,y,z)，失败返回 None。"""
    if v is None:
        return None
    try:
        return (round(float(v.x), 2), round(float(v.y), 2), round(float(v.z), 2))
    except Exception:
        pass
    try:
        return (round(float(v[0]), 2), round(float(v[1]), 2), round(float(v[2]), 2))
    except Exception:
        pass
    try:
        return str(v)[:50]
    except Exception:
        return None


def _gw_vec3(v):
    """严格取三维向量；非向量返回 None（_vecnum 会把任意对象转成字符串，不能用于判断）。"""
    if v is None:
        return None
    if type(v) in (int, float, bool, str):
        return None
    try:
        return (round(float(v.x), 2), round(float(v.y), 2), round(float(v.z), 2))
    except Exception:
        pass
    try:
        return (round(float(v[0]), 2), round(float(v[1]), 2), round(float(v[2]), 2))
    except Exception:
        return None


def _gw_elem_pos(e):
    """从一个实体/节点对象取世界坐标：先试引擎取位置方法，再读属性字典。"""
    for mn in ('GetWorldPosition', 'getWorldPosition', 'GetPosition',
               'getPosition', 'getPosition3D', 'GetPos', 'getPos',
               'GetWorldPos', 'getWorldPos'):
        try:
            fn = getattr(e, mn, None)
        except Exception:
            fn = None
        if fn is None:
            continue
        try:
            r = _gw_vec3(fn())
            if r is not None:
                if 'World' in mn or 'world' in mn:
                    return r            # 已经是屏幕坐标
                # getPosition 返回的是相对父节点：逐层累加祖先偏移，
                # 否则落点会整体偏左上（父容器有正偏移时）
                px, py = r[0], r[1]
                try:
                    par = getattr(e, 'getParent', lambda: None)()
                except Exception:
                    par = None
                depth = 0
                while par is not None and depth < 10:
                    try:
                        pp = _gw_vec3(par.getPosition())
                    except Exception:
                        pp = None
                    if pp is not None:
                        px += pp[0]
                        py += pp[1]
                    try:
                        par = getattr(par, 'getParent', lambda: None)()
                    except Exception:
                        par = None
                    depth += 1
                return (px, py, r[2] if len(r) > 2 else 0.0)
        except Exception:
            pass
    d = getattr(e, '__dict__', None)
    if type(d) is dict:
        for kk in ('worldPosition', 'worldPos', 'world_position',
                   'position', 'Position', 'pos', 'm_position', 'nodePos'):
            if kk not in d:
                continue
            try:
                r = _gw_vec3(d[kk])
                if r is not None:
                    return r
            except Exception:
                pass
    return None


def _gw_elem_id(e):
    """从实体上取式神 id，取不到返回 -1。"""
    d = getattr(e, '__dict__', None)
    if type(d) is dict:
        for ik in ('heroId', 'ghostId', 'modelId', 'cfgId', 'unitId', 'id'):
            if ik not in d:
                continue
            try:
                return int(d[ik])
            except Exception:
                pass
    return -1


def _gw_pos_scan(sc, skip=(), only=None):
    """扫场景容器，找元素带真实世界坐标的那些（减速/冰冻下坐标依然准确）。
    只读一层、每容器最多 12 个元素；一旦锁定字段（only）就只扫它，
    避免每帧对全部属性做 getattr 把游戏拖卡。"""
    out = []
    d = getattr(sc, '__dict__', None)
    if type(d) is not dict:
        return out
    keys = [only] if only else list(d.keys())
    for k in keys:
        if k in skip:
            continue
        try:
            v = d[k]
        except Exception:
            continue
        tv = type(v)
        if tv is list:
            try:
                items = v[:12]
            except Exception:
                continue
        elif tv is dict:
            try:
                items = list(v.values())[:12]
            except Exception:
                continue
        else:
            continue
        pts = []
        cls = '?'
        for e in items:
            if e is None or type(e) in (int, float, bool, str, tuple, list, dict):
                continue
            cls = type(e).__name__
            p = _gw_elem_pos(e)
            if p is None:
                continue
            pts.append((_gw_elem_id(e), p))
        if pts:
            try:
                n = len(v)
            except Exception:
                n = len(pts)
            out.append((k, cls, n, pts))
    return out


def _gw_global_pos(limit=30):
    """扫一遍全堆，找带世界坐标的 Ghost/Model 对象。
    只做一层、只看类名、调用方限流，避免上次全堆递归把内存吃爆。"""
    import gc
    out = []
    try:
        objs = gc.get_objects()
    except Exception:
        return out
    SKIP = ('int', 'float', 'bool', 'str', 'bytes', 'list', 'dict', 'tuple', 'set',
            'frozenset', 'type', 'function', 'method', 'builtin_function_or_method',
            'frame', 'traceback', 'code', 'cell', 'module', 'property',
            'staticmethod', 'classmethod', 'getset_descriptor', 'wrapper_descriptor')
    for o in objs:
        try:
            tn = type(o).__name__
        except Exception:
            continue
        if tn in SKIP:
            continue
        if ('Ghost' not in tn) and ('Model' not in tn) and ('Entity' not in tn):
            continue
        p = _gw_elem_pos(o)
        if p is None:
            continue
        out.append((tn, _gw_elem_id(o), p))
        if len(out) >= limit:
            break
    return out


def _gw_dirscan(obj, tags):
    """按关键词扫 dir(obj) 暴露的属性。
    场景对象的 __dict__ 只有 59 项（不含道具/进度），但 C++ 侧还暴露了大量
    getter —— 这些只出现在 dir() 里，__dict__ 差分永远看不到。"""
    out = []
    try:
        names = dir(obj)
    except Exception:
        return out
    CALLABLE = ('method', 'builtin_function_or_method', 'function', 'property',
                'wrapper_descriptor', 'getset_descriptor', 'method_descriptor',
                'cython_function_or_method', 'classmethod', 'staticmethod')
    for k in names:
        lk = k.lower()
        if not any(t in lk for t in tags):
            continue
        try:
            v = getattr(obj, k)
        except Exception:
            out.append('%s=<读取失败>' % k)
            continue
        tv = type(v).__name__
        if tv in CALLABLE:
            out.append('%s()' % k)
            continue
        try:
            s = str(v)[:200]
        except Exception:
            s = '?'
        out.append('%s(%s)=%s' % (k, tv, s))
    return out


def _gw_itemscan(sc, sing):
    """找道具对象：名字或属性含 item/prop/gift/bonus/tool/drop 的都列出来。
    道具从右往左匀速移动、还带上下浮动，所以它一定是个带坐标的节点。"""
    out = []
    KEY = ('item', 'prop', 'gift', 'bonus', 'tool', 'drop', 'award', 'coin')
    for root, tag in ((sc, 'S'), (sing, 'G')):
        if root is None:
            continue
        try:
            names = dir(root)
        except Exception:
            continue
        for n in names:
            ln = n.lower()
            if not any(k in ln for k in KEY):
                continue
            try:
                v = getattr(root, n)
            except Exception:
                out.append('%s.%s=<读取失败>' % (tag, n))
                continue
            tv = type(v).__name__
            if tv in ('list', 'tuple'):
                try:
                    cnt = len(v)
                except Exception:
                    cnt = -1
                head = ''
                if cnt > 0:
                    try:
                        e0 = v[0]
                        if type(e0) in (int, float, bool, str):
                            head = 'elem=%s %s' % (type(e0).__name__, str(e0)[:40])
                        else:
                            head = 'elemcls=%s pos=%s id=%d' % (
                                type(e0).__name__, _gw_elem_pos(e0), _gw_elem_id(e0))
                    except Exception:
                        pass
                out.append('%s.%s list n=%d %s' % (tag, n, cnt, head))
            elif tv == 'dict':
                try:
                    cnt = len(v)
                except Exception:
                    cnt = -1
                head = ''
                if cnt > 0:
                    try:
                        k0 = list(v.keys())[0]
                        head = 'first k=%s v=%s' % (str(k0)[:30], str(v[k0])[:80])
                    except Exception:
                        pass
                out.append('%s.%s dict n=%d %s' % (tag, n, cnt, head))
            elif tv not in ('method', 'builtin_function_or_method', 'function',
                            'property', 'getset_descriptor', 'wrapper_descriptor'):
                out.append('%s.%s(%s)=%s' % (tag, n, tv, str(v)[:80]))
    return out


def _gw_movers(max_objs=500, top=20):
    """全堆找「同一类有多个实例、且各自带坐标」的对象组。
    道具是从右往左移动的节点，一定属于这类：同类多个、坐标各不相同、
    随时间 x 递减 y 抖动。式神同理，所以这也能顺带验证有没有真实坐标。"""
    import gc
    KEY = ('item', 'prop', 'gift', 'bonus', 'tool', 'drop', 'award', 'coin',
           'buff', 'effect', 'node', 'sprite', 'ghost', 'model', 'icon')
    groups = {}
    total = 0
    for o in gc.get_objects():
        try:
            tn = type(o).__name__
        except Exception:
            continue
        if not any(k in tn.lower() for k in KEY):
            continue
        p = _gw_elem_pos(o)
        if p is None:
            continue
        groups.setdefault(tn, []).append((_gw_elem_id(o), p))
        total += 1
        if total >= max_objs:
            break
    out = []
    for tn, lst in sorted(groups.items(), key=lambda x: -len(x[1])):
        out.append('%s n=%d %s' % (tn, len(lst), str(lst[:4])[:220]))
    return out[:top]


def _gw_nodes(ytop=520, limit=40):
    """找上半个屏幕里带坐标的 Node —— 道具就飘在这条带上（式神在下半部）。
    返回 [(x, y, 名字线索), ...]，按 x 从大到小（右侧先出现）。"""
    import gc
    out = []
    objs = []
    for o in gc.get_objects():
        try:
            tn = type(o).__name__
        except Exception:
            continue
        if tn not in ('Node', 'Sprite', 'Widget', 'Layer'):
            continue
        p = _gw_elem_pos(o)
        if p is None:
            continue
        try:
            x = float(p[0])
            y = float(p[1])
        except Exception:
            continue
        if not (1.0 < x < 4000.0 and 1.0 < y < float(ytop)):
            continue
        nm = ''
        for k in ('name', '_name', 'getName', 'modelName', 'resName', 'fileName'):
            try:
                v = getattr(o, k, None)
                if callable(v):
                    v = v()
                if v:
                    nm = str(v)[:40]
                    break
            except Exception:
                pass
        out.append((x, y, nm))
        objs.append(o)
        if len(out) >= limit:
            break
    # 道具只能靠位置认、__dict__ 又是空的：必须从 C++ 暴露的接口摸。
    # 依次看 完整方法名 / 子节点 / 父节点 / userData-tag，类型标识一般在其中之一。
    if objs and not _gw_seen.get('nodedump'):
        _gw_seen['nodedump'] = 1
        try:
            o0 = objs[0]
            _gw_seen['ndump'] = ['NDIR cls=%s' % type(o0).__name__,
                                 '   M ' + ','.join(sorted(dir(o0)))[:1800]]
            # 子节点：贴图名通常在 children 上
            for mn in ('getChildren', 'children', 'getChilds', 'getChildByName'):
                try:
                    v = getattr(o0, mn, None)
                    if v is None:
                        continue
                    ch = v() if callable(v) else v
                    if ch is None:
                        continue
                    try:
                        cnt = len(ch)
                    except Exception:
                        cnt = -1
                    _gw_seen['ndump'].append('   CH %s n=%s' % (mn, cnt))
                    _lst = list(ch)[:10] if cnt != -1 else []
                    for c in _lst:
                        nm = ''
                        for k in ('name', '_name', 'getName', 'getSpriteFrameName',
                                  'textureName', 'resName', 'fileName'):
                            try:
                                vv = getattr(c, k, None)
                                if callable(vv):
                                    vv = vv()
                                if vv:
                                    nm = str(vv)[:40]
                                    break
                            except Exception:
                                pass
                        _gw_seen['ndump'].append('      C cls=%s name=%s'
                                                 % (type(c).__name__, nm))
                except Exception:
                    pass
            # 父节点：道具层可能按类型分节点
            for mn in ('getParent', 'parent', '_parent', 'getRootNode'):
                try:
                    v = getattr(o0, mn, None)
                    if v is None:
                        continue
                    p = v() if callable(v) else v
                    if p is None:
                        continue
                    nm = ''
                    for k in ('name', '_name', 'getName'):
                        try:
                            vv = getattr(p, k, None)
                            if callable(vv):
                                vv = vv()
                            if vv:
                                nm = str(vv)[:40]
                                break
                        except Exception:
                            pass
                    _gw_seen['ndump'].append('   PA %s cls=%s name=%s'
                                             % (mn, type(p).__name__, nm))
                except Exception:
                    pass
            # userData / tag / 各种 id
            for mn in ('getUserData', 'userData', 'getTag', 'tag', '_tag',
                       'getId', 'getItemId', 'getItemType', 'getType',
                       'getIndex', 'getLocalZOrder', 'getOpacity'):
                try:
                    v = getattr(o0, mn, None)
                    if v is None:
                        continue
                    if callable(v):
                        v = v()
                    if v is not None:
                        _gw_seen['ndump'].append('   UD %s=%s' % (mn, str(v)[:120]))
                except Exception:
                    pass
            # 从抓到的节点爬到根，递归打印节点树：道具层叫什么一眼能看到
            try:
                _rt = o0
                for _ in range(30):
                    _pp = _rt.getParent() if hasattr(_rt, 'getParent') else None
                    if _pp is None:
                        break
                    _rt = _pp
                _tree = _gw_tree(_rt, 4, 140)
                _gw_seen['ndump'].append('TREE root=%s n=%d'
                                         % (type(_rt).__name__, len(_tree)))
                for _tl in _tree:
                    _gw_seen['ndump'].append('   T ' + _tl)
            except Exception:
                pass
            # 全堆 Node 名字统计：有没有 item/drop/fly 这类层一目了然
            try:
                import gc as _gc11
                _nm11 = {}
                for _o11 in _gc11.get_objects():
                    if type(_o11).__name__ != 'Node':
                        continue
                    try:
                        _v11 = _o11.getName()
                    except Exception:
                        continue
                    if not _v11:
                        continue
                    _nm11[_v11] = _nm11.get(_v11, 0) + 1
                _top11 = sorted(_nm11.items(), key=lambda x: -x[1])[:40]
                _gw_seen['ndump'].append('NODENAMES n=%d' % len(_nm11))
                for _k11, _c11 in _top11:
                    _gw_seen['ndump'].append('   NM %s x%d' % (str(_k11)[:40], _c11))
            except Exception:
                pass
        except Exception:
            pass
    out.sort(key=lambda t: -t[0])
    return out


def _gw_subtree(o, depth=3, maxnodes=50):
    """递归打印节点子树，尽量把贴图名挖出来。
    道具图标是 Buff0Panel 这类容器，类型藏在更深一层 Image 的 fileName 上。"""
    out = []
    q = [(o, 0)]
    while q and len(out) < maxnodes:
        n, d = q.pop(0)
        try:
            cls = type(n).__name__
        except Exception:
            cls = '?'
        nm = ''
        try:
            v = getattr(n, 'getName', None)
            if v is not None:
                v = v() if callable(v) else v
                if v:
                    nm = str(v)[:30]
        except Exception:
            pass
        fn = ''
        for k in ('getFileName', 'getSpriteFrameName', 'getTextureName',
                  'getResourceName', 'getImageName'):
            try:
                v = getattr(n, k, None)
                if v is None:
                    continue
                v = v() if callable(v) else v
                if v:
                    fn = str(v)[:45]
                    break
            except Exception:
                pass
        out.append('%s%s %s file=%s' % ('  ' * d, cls, nm, fn))
        if d < depth:
            try:
                for c in list(n.getChildren()):
                    q.append((c, d + 1))
            except Exception:
                pass
    return out


def _gw_floaters(ytop=520, maxnodes=500, dump=False):
    """道具靠运动特征认：上半屏、y 上下浮动、x 往左走。
    式神 y 固定在下半屏、UI 面板也不动，所以「y 有没有变化」是最干净的分界。
    用 getNodeGID 做稳定 key，累计每帧的 y 位移，超过阈值就是飞行物。"""
    import gc
    import time
    now = time.time()
    track = _gw_seen.get('ftrack')
    if type(track) is not dict:
        track = {}
        _gw_seen['ftrack'] = track
    scanned = 0
    first = None
    # 全堆遍历很贵（几百个 Node × 多个 getattr），限到 1 秒一次；
    # 其余调用只刷新下面已跟踪的那几只有坐标的对象，微秒级。
    _needScan = (now - _gw_seen.get('fts', 0.0)) > 1.0
    if _needScan:
        _gw_seen['fts'] = now
    # Node 列表缓存 5 秒：gp.get_objects() 每次都要遍历整个堆（几万个对象），
    # 是这块最贵的操作。缓存后只做「读坐标」，成本降到原来的几分之一。
    _nc = _gw_seen.get('nodecache')
    if _needScan:
        # 每次扫描都重建：道具是动态生成的，缓存 5 秒等于让新道具等 5 秒才可见
        try:
            _nc = [o for o in gc.get_objects()
                   if type(o).__name__ in ('Node', 'Sprite', 'Widget', 'Layer')]
        except Exception:
            _nc = []
        _gw_seen['nodecache'] = _nc
        _gw_seen['nodet'] = now
    _tbudget = now + 0.09          # 时间预算：超了就先收，别把游戏拖卡
    for o in (_nc if (_needScan and _nc) else ()):
        if time.time() > _tbudget:
            break
        try:
            if type(o).__name__ != 'Node':
                continue
        except Exception:
            continue
        p = _gw_elem_pos(o)
        if p is None:
            continue
        try:
            x = float(p[0])
            y = float(p[1])
        except Exception:
            continue
        if not (0.0 < y < float(ytop) and 0.0 < x < 4000.0):
            continue
        try:
            gid = int(o.getNodeGID())
        except Exception:
            gid = id(o) & 0xFFFFFF
        st = track.get(gid)
        if st is None:
            track[gid] = [x, y, now, 0.0, o, 0.0, 0.0]
        else:
            st[3] += abs(y - st[1])
            st[0] = x
            st[1] = y
            st[2] = now
            st[4] = o
        scanned += 1
        if scanned >= maxnodes:
            break
    # 已跟踪的道具每轮都重读一次坐标：只碰这几个对象，开销可忽略，
    # 但更新频率从 1s 提到 0.1s，落点才跟得上道具移动。
    for _g13, _v13 in list(track.items()):
        try:
            _p13 = _gw_elem_pos(_v13[4])
        except Exception:
            continue
        if _p13 is None:
            continue
        try:
            _x13 = float(_p13[0])
            _y13 = float(_p13[1])
        except Exception:
            continue
        if not (0.0 < _y13 < float(ytop) and 0.0 < _x13 < 4000.0):
            continue
        # 先算速度再覆盖旧值：豆子有飞行时间，落点要按速度往前推
        try:
            while len(_v13) < 7:
                _v13.append(0.0)
            _dt13 = now - _v13[2]
            if _dt13 > 0.03:
                _v13[5] = (_x13 - _v13[0]) / _dt13
                _v13[6] = (_y13 - _v13[1]) / _dt13
        except Exception:
            pass
        if abs(_y13 - _v13[1]) > 0.5:
            _v13[3] += abs(_y13 - _v13[1])
        _v13[0] = _x13
        _v13[1] = _y13
        _v13[2] = now

    for g in [k for k, v in track.items() if now - v[2] > 3.0]:
        del track[g]
    res = []
    for g, v in track.items():
        if v[3] >= 3.0 and (now - v[2]) < 1.2:
            res.append((v[0], v[1], g, v[3], v[4]))
    res.sort(key=lambda t: -t[0])
    # 对真正的飞行物做一次结构转储（比抓 Buff0Panel 那种 UI 有用得多）
    if dump and res and not _gw_seen.get('nodedump'):
        _gw_seen['nodedump'] = 1
        try:
            o0 = res[0][4]
            _gw_seen['ndump'] = ['FLOATER gid=%s cls=%s'
                                 % (res[0][2], type(o0).__name__)]
            for mn in ('getName', 'getTag', 'getContentSize', 'getLocalZOrder',
                       'getNodeGID', 'getFileName'):
                try:
                    v = getattr(o0, mn, None)
                    if v is None:
                        continue
                    v = v() if callable(v) else v
                    if v is not None:
                        _gw_seen['ndump'].append('   A %s=%s' % (mn, str(v)[:80]))
                except Exception:
                    pass
            for mn in ('getChildren', 'children'):
                try:
                    v = getattr(o0, mn, None)
                    if v is None:
                        continue
                    ch = v() if callable(v) else v
                    if ch is None:
                        continue
                    _lst = list(ch)
                    _gw_seen['ndump'].append('   CH %s n=%d' % (mn, len(_lst)))
                    # 单层看不出类型：贴图名在更深的 Image 上，递归挖三层
                    _gw_seen['ndump'].append('SUB:')
                    for _sl in _gw_subtree(o0, 3, 40):
                        _gw_seen['ndump'].append('      ' + _sl)
                except Exception:
                    pass
            try:
                _rt = o0
                for _ in range(30):
                    _pp = _rt.getParent()
                    if _pp is None:
                        break
                    _rt = _pp
                _tree = _gw_tree(_rt, 4, 140)
                _gw_seen['ndump'].append('TREE n=%d' % len(_tree))
                for _tl in _tree:
                    _gw_seen['ndump'].append('   T ' + _tl)
            except Exception:
                pass
            try:
                import gc as _gc11
                _nm11 = {}
                for _o11 in _gc11.get_objects():
                    if type(_o11).__name__ != 'Node':
                        continue
                    try:
                        _v11 = _o11.getName()
                    except Exception:
                        continue
                    if not _v11:
                        continue
                    _nm11[_v11] = _nm11.get(_v11, 0) + 1
                _top11 = sorted(_nm11.items(), key=lambda x: -x[1])[:40]
                _gw_seen['ndump'].append('NODENAMES n=%d' % len(_nm11))
                for _k11, _c11 in _top11:
                    _gw_seen['ndump'].append('   NM %s x%d' % (str(_k11)[:40], _c11))
            except Exception:
                pass
        except Exception as _e14:
            _gw_seen['ndump'] = ['FLOATERERR %s' % str(_e14)[:180]]
    # 坐标来源探针：getPosition 是父节点局部坐标，getWorldPosition 才是屏幕坐标。
    # 如果只有前者，就缺了父层偏移 —— 落点会整体偏。
    if dump and res and not _gw_seen.get('poschk'):
        _gw_seen['poschk'] = 1
        try:
            _o = res[0][4]
            _a = _gw_vec3(getattr(_o, 'getPosition')()) if getattr(_o, 'getPosition', None) else None
            _b = _gw_vec3(getattr(_o, 'getWorldPosition')()) if getattr(_o, 'getWorldPosition', None) else None
            _pp2 = None
            try:
                _par = getattr(_o, 'getParent', lambda: None)()
                if _par is not None and getattr(_par, 'getPosition', None):
                    _pp2 = _gw_vec3(_par.getPosition())
            except Exception:
                _pp2 = None
            # 这里在 _gw_floaters 内部，拿不到 _gw_auto 的 lines/flush，
            # 只能写回 ndump 由上层输出
            _gw_seen.setdefault('ndump', []).append(
                'POSCHK gp=%s gwp=%s parent=%s used=%s'
                % (_a, _b, _pp2, str(res[0][:2])))
        except Exception:
            pass

    return res


def _gw_tree(root, maxdepth=4, maxnodes=140):
    """从 root 广度遍历节点树，输出「缩进 类名 名字 可见 位置」。
    道具是独立一层，名字通常带 item/drop/fly，靠这个能定位到它。"""
    out = []
    q = [(root, 0)]
    while q and len(out) < maxnodes:
        n, d = q.pop(0)
        try:
            cls = type(n).__name__
        except Exception:
            cls = '?'
        nm = ''
        try:
            v = n.getName()
            nm = str(v) if v else ''
        except Exception:
            pass
        vis = ''
        try:
            vis = 'V' if n.isVisible() else '-'
        except Exception:
            pass
        pos = _gw_elem_pos(n)
        ps = ('%.0f,%.0f' % (pos[0], pos[1])) if pos else ''
        out.append('%s%s %s %s %s' % ('  ' * d, cls, nm, vis, ps))
        if d < maxdepth:
            try:
                for c in list(n.getChildren()):
                    q.append((c, d + 1))
            except Exception:
                pass
    return out


def _gw_settle(sc, sing):
    """结算界面探针：把场景/单例上所有非空容器连同内容打出来。
    rewardHeroList 在这条链路上读不到，就得先找到碎片到底挂在哪个字段。"""
    out = []
    for root, tag in ((sc, 'S'), (sing, 'G')):
        if root is None:
            continue
        try:
            names = dir(root)
        except Exception:
            continue
        for n in names:
            if n.startswith('_'):
                continue
            try:
                v = getattr(root, n)
            except Exception:
                continue
            t = type(v)
            if t not in (list, tuple, dict):
                continue
            try:
                ln = len(v)
            except Exception:
                ln = -1
            if ln <= 0:
                continue
            out.append('%s.%s %s n=%d %s'
                       % (tag, n, t.__name__, ln, str(v)[:220]))
    return out


def _gw_snap(sc):
    """场景快照：标量属性 + 关键表。用于逐帧差分找「会变的字段」。
    减速/冰冻道具的开关一定体现在某个字段上，差分能把候选直接筛出来。"""
    snap = {}
    d = getattr(sc, '__dict__', None)
    if type(d) is not dict:
        return snap
    KEYT = ('FairGhostInfoList', 'EffectGhostInfoList', 'EffectGhostList',
            'ChoosenModelList', 'FairGhostList', 'GhostItemList')
    for k in d.keys():
        try:
            v = d[k]
        except Exception:
            continue
        tv = type(v)
        if tv in (int, float, bool):
            snap[k] = v
        elif tv is str:
            snap[k] = v[:60]
        elif tv in (list, tuple):
            try:
                n = len(v)
            except Exception:
                continue
            if k in KEYT:
                try:
                    snap[k] = str(list(v))[:1500]
                except Exception:
                    pass
            elif n <= 24:
                inner = []
                for e in v:
                    te = type(e)
                    if te in (int, float, bool, str):
                        inner.append(str(e)[:24])
                    elif te in (list, tuple):
                        try:
                            if len(e) <= 8:
                                inner.append('(' + ','.join(str(x)[:12] for x in e) + ')')
                        except Exception:
                            pass
                if inner:
                    snap[k] = '|'.join(inner)[:600]
    return snap


def _gw_auto(out, state, seconds, stopflag):
    """持续采样：每 0.2s 记一次实体数量，实体出现后 dump 一次字段。
    行走只有 60s 左右，必须连续采样而不是隔几秒探一次。"""
    import gc, time, traceback, os
    SAFE = ('int', 'float', 'bool', 'str', 'tuple', 'list', 'dict', 'NoneType')
    # 分块调用（C++ 侧每 30s 一次），续写已有时间线
    lines = []
    try:
        if os.path.exists(out):
            lines = open(out).read().split('\n')[-6000:]
    except Exception:
        lines = []
    seen = {}
    best = -1
    marker = os.path.join(os.path.dirname(out), 'probe_dumped.flag')
    try:
        dumped = os.path.exists(marker)
    except Exception:
        dumped = False
    sc = None
    meta_done = False
    t0 = time.time()
    lines.append('--- round start')
    # dirscan 每个采样块重打一次：一次性打印会被后续块的输出挤出窗口
    _gw_seen['dirscan'] = 0
    _gw_seen['itemscan'] = 0
    _gw_seen['nodedump'] = 0
    # 列表去重键按轮重置，否则长度不变就再也不 dump（F[] 曾因此一直缺失）
    for _k in ('L_FairGhostInfoList', 'L_EffectGhostInfoList', 'L_ChoosenModelList'):
        _gw_seen.pop(_k, None)
    last_scan = -99.0
    last_state = 0.0
    last_meta_t = 0.0
    posn = 0

    def flush():
        try:
            fh = open(out, 'w')
            fh.write('\n'.join(lines[-6000:]))
            fh.close()
        except Exception:
            pass

    lines.append('auto start')
    flush()
    while (time.time() - t0) < seconds:
        try:
            if os.path.exists(stopflag):
                lines.append('stop flag at %.1f' % (time.time() - t0))
                break
        except Exception:
            pass
        now = time.time()
        try:
            # 当前场景不是行走场景（已切到结算/押注）就丢掉重找，
            # 否则一个 30s 采样块会全部耗在 GhostWalkRewardScene 上，
            # C++ 那边只能读到上一局残留的 gw_targets，位置全错。
            if sc is not None:
                try:
                    if getattr(sc, 'IsWalkStart', None) is not True:
                        sc = None
                except Exception:
                    sc = None
            if sc is None and (now - last_scan) > 2.0:
                last_scan = now
                global _gw_sing
                cand = []
                for o in gc.get_objects():
                    try:
                        tn = type(o).__name__
                        # 按 __module__ 认单例，比类名可靠（同名类到处都有）
                        if _gw_sing is None:
                            try:
                                _md9 = getattr(type(o), '__module__', '') or ''
                            except Exception:
                                _md9 = ''
                            if 'ghostwalk' in _md9.lower():
                                _gw_sing = o
                        if 'Ghost' in tn and hasattr(o, 'monsterEntities'):
                            sc2 = 0
                            for nm3 in ('EffectGhostList', 'entities', 'monsterEntities',
                                        'heroEntities', 'npcEntities'):
                                try:
                                    v = getattr(o, nm3, None)
                                    if type(v) is dict or type(v) is list:
                                        sc2 += len(v) * (10 if nm3 == 'EffectGhostList' else 1)
                                except Exception:
                                    pass
                            try:
                                if getattr(o, 'IsSceneObjectsLoaded', False):
                                    sc2 += 5
                            except Exception:
                                pass
                            cand.append((sc2, tn, o))
                    except Exception:
                        pass
                if cand:
                    # 优先选「正在行走」的场景（有 IsWalkStart 且为 True）。
                    # GambleScene 因为 FairGhostList 有 36 条会拿高分，但它没有
                    # IsWalkStart，选中它会让状态文件一直是 walk=0。
                    cand.sort(key=lambda x: -x[0])
                    picked = None
                    for _s, _tn, _o in cand:
                        try:
                            if getattr(_o, 'IsWalkStart', None) is True:
                                picked = (_s, _tn, _o)
                                break
                        except Exception:
                            pass
                    if picked is None:
                        picked = cand[0]
                    sc = picked[2]
                    lines.append('scene=%s id=%x score=%d cands=%d walk=%s' % (
                        picked[1], id(sc), picked[0], len(cand),
                        getattr(sc, 'IsWalkStart', None)))
                    flush()
            if sc is not None:
                # 场景一出现就拆 entityMap：n=4 且值是 dict，极可能是按阵营分的实体表
                if not meta_done:
                    meta_done = True
                    try:
                        em = getattr(sc, 'entityMap', None)
                        if type(em) is dict:
                            lines.append('META entityMap n=%d keys=%s' % (len(em), str(list(em.keys())[:8])))
                            for k in list(em.keys())[:6]:
                                inner = em[k]
                                tn3 = type(inner).__name__
                                if tn3 == 'dict':
                                    ik = list(inner.keys())[:6]
                                    first_cls = ''
                                    if len(inner) > 0:
                                        first_cls = type(inner[list(inner.keys())[0]]).__name__
                                    lines.append('   em[%s] dict n=%d keys=%s firstcls=%s' % (k, len(inner), str(ik), first_cls))
                                elif tn3 == 'list':
                                    lines.append('   em[%s] list n=%d elemcls=%s' % (k, len(inner), ','.join(type(x).__name__ for x in inner[:4])))
                                else:
                                    lines.append('   em[%s] %s' % (k, tn3))
                        else:
                            lines.append('META entityMap type=%s' % type(em).__name__)
                    except Exception:
                        pass
                    flush()
                if (now - last_meta_t) > 0.25:   # 0.25s 刷新一次目标坐标，降低点击滞后
                    last_meta_t = now
                    # 3a) 场景实例属性是否新增（行走数据可能挂在后加的字段上）
                    try:
                        sid = id(sc)
                        ks = set(sc.__dict__.keys())
                        if _gw_seen.get('sid') != sid:
                            _gw_seen['sid'] = sid
                            _gw_seen['keys'] = ks
                            # 换局后重新判定位置源（旧局锁定的字段/失败标记不能沿用）
                            for _k9 in ('rppick', 'rpdead', 'rpcount', 'rpsig'):
                                _gw_seen.pop(_k9, None)
                            lines.append('SCENE id=%x cls=%s n_keys=%d' % (
                                sid, type(sc).__name__, len(ks)))
                            lines.append('ALLKEYS ' + ','.join(sorted(ks)))
                            flush()
                        elif ks != _gw_seen.get('keys'):
                            prev = _gw_seen.get('keys') or set()
                            lines.append('KEYS +%s -%s' % (sorted(ks - prev)[:12], sorted(prev - ks)[:12]))
                            _gw_seen['keys'] = ks
                            flush()
                    except Exception:
                        pass
                    # 3a2) EffectGhostList：行走式神的显示列表，最可疑
                    try:
                        eg = getattr(sc, 'EffectGhostList', None)
                        if type(eg) is list:
                            neg = len(eg)
                            if _gw_seen.get('eg') != neg:
                                _gw_seen['eg'] = neg
                                cls = ','.join(type(x).__name__ for x in eg[:6])
                                lines.append('EFFECT n=%d elemcls=%s' % (neg, cls))
                                if neg > 0:
                                    e0 = eg[0]
                                    d0 = getattr(e0, '__dict__', None)
                                    lines.append('EFFECT[0] cls=%s' % type(e0).__name__)
                                    if type(d0) is dict:
                                        for kk in list(d0.keys())[:40]:
                                            try:
                                                v = d0[kk]
                                                t2 = type(v).__name__
                                                if t2 in SAFE:
                                                    lines.append('   e.%s : %s = %s' % (kk, t2, str(v)[:60]))
                                                else:
                                                    lines.append('   e.%s : %s' % (kk, t2))
                                            except Exception:
                                                pass
                                flush()
                        elif _gw_seen.get('eg') != -1:
                            _gw_seen['eg'] = -1
                            lines.append('EFFECT absent type=%s' % type(eg).__name__)
                            flush()
                    except Exception:
                        pass
                    # 3a2b) REALPOS：直接从实体/显示对象读真实世界坐标。
                    # 按出生时间×速度推算的位置会被减速、冰冻道具带偏，真实坐标不会。
                    try:
                        if not _gw_seen.get('rpdead'):
                            _wk = getattr(sc, 'IsWalkStart', False)
                            onlyk = _gw_seen.get('rppick')
                            rs = _gw_pos_scan(sc, skip=('currentCamera', 'camera',
                                                        'mainCamera', 'uiCamera'),
                                              only=onlyk)
                            if rs and not onlyk:
                                # 锁定「元素带 heroId 且数量最多」的容器，之后只扫它
                                best = None
                                for a in rs:
                                    if a[3] and a[3][0][0] >= 0:
                                        if best is None or a[2] > best[2]:
                                            best = a
                                if best is not None:
                                    _gw_seen['rppick'] = best[0]
                                    lines.append('REALPOS PICK field=%s cls=%s n=%d' % (
                                        best[0], best[1], best[2]))
                                    flush()
                                else:
                                    # 只有真的在行走时才计数：押注界面本来就没有实体
                                    if _wk:
                                        c9 = _gw_seen.get('rpcount', 0) + 1
                                        _gw_seen['rpcount'] = c9
                                        if c9 >= 4:
                                            # 没有容器带 heroId，读到的坐标无法关联优先级：
                                            # 关掉本段，省掉每帧全属性扫描的开销
                                            _gw_seen['rpdead'] = 1
                                            lines.append('REALPOS DEAD 无字段带 heroId，回退时间推算')
                                            flush()
                            if not rs and _wk:
                                # 场景一层容器里没有坐标：退到全堆找 Ghost/Model/Entity 对象。
                                # 限流 4 秒、最多 5 次，避免拖慢游戏。
                                if (now - _gw_seen.get('gp_t', 0.0)) > 4.0 \
                                        and _gw_seen.get('gp_n', 0) < 5:
                                    _gw_seen['gp_t'] = now
                                    _gw_seen['gp_n'] = _gw_seen.get('gp_n', 0) + 1
                                    gp = _gw_global_pos()
                                    if gp:
                                        lines.append('GPOS n=%d' % len(gp))
                                        for tn7, hid7, p7 in gp[:12]:
                                            lines.append('   G %s id=%d p=%s' % (tn7, hid7, p7))
                                        flush()
                                    else:
                                        lines.append('GPOS 空（第 %d 次）'
                                                     % _gw_seen.get('gp_n', 0))
                                        flush()
                            if rs:
                                sig9 = '|'.join('%s:%s' % (a[0], a[1]) for a in rs)
                                if _gw_seen.get('rpsig') != sig9:
                                    _gw_seen['rpsig'] = sig9
                                    lines.append('REALPOS src=%d' % len(rs))
                                    for a in rs[:10]:
                                        e0 = a[3][0] if a[3] else (-1, (0, 0, 0))
                                        lines.append('   R %s cls=%s n=%d id=%d p=%s' % (
                                            a[0], a[1], a[2], e0[0], e0[1]))
                                    flush()
                                # 主位置源：元素带 heroId 且数量最接近在场数的那个
                                pick = None
                                for a in rs:
                                    if a[3] and a[3][0][0] >= 0:
                                        pick = a
                                        break
                                if pick is None:
                                    pick = rs[0]
                                fp = os.path.join(os.path.dirname(out), 'gw_pos.txt')
                                try:
                                    fq = fp + '.tmp'
                                    fwp = open(fq, 'w')
                                    fwp.write('%s|%s|%d\n' % (pick[0], pick[1], pick[2]))
                                    for eid, p in pick[3]:
                                        fwp.write('%d|%.2f|%.2f|%.2f\n' % (
                                            eid, p[0], p[1], p[2]))
                                    fwp.close()
                                    try:
                                        os.remove(fp)
                                    except Exception:
                                        pass
                                    os.rename(fq, fp)
                                except Exception:
                                    pass
                    except Exception:
                        pass
                    # 3a2c) 差分快照：行走时减速/冰冻道具一定会在某个字段上留痕迹。
                    # 每 0.5s 把场景的标量属性 + 三张关键表存一份，和上一份逐项比，
                    # 变了的字段直接打出来。同时单独盯 FairGhostInfoList 的速度列。
                    try:
                        _wk9 = getattr(sc, 'IsWalkStart', False)
                        # 行走时扫一次 dir()，找道具/减速/冰冻相关的暴露属性。
                        # 这些名字不在 __dict__ 里，只有 dir() 能看到。
                        if _wk9 and not _gw_seen.get('dirscan'):
                            _gw_seen['dirscan'] = 1
                            try:
                                _tags = ('item', 'prop', 'buff', 'speed', 'slow',
                                         'freeze', 'ice', 'effect', 'tool', 'debuff',
                                         'status', 'move', 'add', 'rate', 'per')
                                _dh = _gw_dirscan(sc, _tags)
                                lines.append('DIRSCAN n=%d' % len(_dh))
                                for _h9 in _dh[:150]:
                                    lines.append('   D ' + _h9)
                                flush()
                                _dh2 = _gw_dirscan(type(sc), _tags)
                                lines.append('CDIRSCAN n=%d' % len(_dh2))
                                for _h9 in _dh2[:80]:
                                    lines.append('   C ' + _h9)
                                flush()
                            except Exception:
                                pass
                            # 道具扫描：每块一次，场景 + 单例都看
                            try:
                                if _wk9 and not _gw_seen.get('itemscan'):
                                    _gw_seen['itemscan'] = 1
                                    _it = _gw_itemscan(sc, _gw_sing)
                                    lines.append('ITEMSCAN n=%d' % len(_it))
                                    for _i10 in _it[:120]:
                                        lines.append('   I ' + _i10)
                                    flush()
                                    # 单例上所有非空容器：道具列表最可能在这里，
                                    # 关键词扫描漏掉时靠这个兜底（比如叫 pendingXxx）
                                    try:
                                        if _gw_sing is not None:
                                            _sc9 = []
                                            for _n11 in dir(_gw_sing):
                                                try:
                                                    _v11 = getattr(_gw_sing, _n11)
                                                except Exception:
                                                    continue
                                                _t11 = type(_v11)
                                                if _t11 not in (list, dict, tuple):
                                                    continue
                                                try:
                                                    _l11 = len(_v11)
                                                except Exception:
                                                    continue
                                                if _l11 <= 0:
                                                    continue
                                                _sc9.append('%s(%s) n=%d %s'
                                                            % (_n11, _t11.__name__, _l11,
                                                               str(_v11)[:160]))
                                            lines.append('SCONTAIN n=%d' % len(_sc9))
                                            for _x11 in _sc9[:60]:
                                                lines.append('   K ' + _x11)
                                            flush()
                                    except Exception:
                                        pass
                                    _mv = _gw_movers()
                                    lines.append('MOVERS n=%d' % len(_mv))
                                    for _i10 in _mv:
                                        lines.append('   V ' + _i10)
                                    flush()
                            except Exception:
                                pass
                            try:
                                import sys as _sys
                                _tn9 = type(sc)
                                lines.append('CLS %s mro=%s' % (
                                    _tn9.__name__,
                                    ','.join(c.__name__ for c in _tn9.__mro__)))
                                flush()
                                _names9 = [n for n in list(_sys.modules.keys())
                                           if ('ghost' in n.lower() or 'fair' in n.lower())]
                                lines.append('MODS %d %s'
                                             % (len(_names9), ','.join(_names9[:30])))
                                flush()
                                _hit9 = []
                                for _nm in _names9:
                                    _m = _sys.modules.get(_nm)
                                    if _m is None:
                                        continue
                                    try:
                                        _d = _m.__dict__
                                    except Exception:
                                        continue
                                    for _k, _v in list(_d.items()):
                                        if _k.startswith('__'):
                                            continue
                                        _lk = _k.lower()
                                        if any(t in _lk for t in
                                               ('item', 'prop', 'buff', 'slow', 'freeze',
                                                'ice', 'tool', 'effect')):
                                            try:
                                                _s = str(_v)[:180]
                                            except Exception:
                                                _s = '?'
                                            _hit9.append('%s.%s=%s' % (_nm, _k, _s))
                                lines.append('MODHIT n=%d' % len(_hit9))
                                for _h9 in _hit9[:120]:
                                    lines.append('   H ' + _h9)
                                flush()
                            except Exception:
                                pass
                        if _wk9 and (now - _gw_seen.get('snap_t', 0.0)) > 0.5:
                            _gw_seen['snap_t'] = now
                            _sn = _gw_snap(sc)
                            _pv = _gw_seen.get('snapd')
                            if _pv is None:
                                _gw_seen['snapd'] = _sn
                                lines.append('SNAP n=%d' % len(_sn))
                                # 首帧把每个字段的当前值都打出来：
                                # 道具在场时，能直接看出哪个字段非零/非空。
                                for _k9 in sorted(_sn):
                                    lines.append('   S %s=%s'
                                                 % (_k9, str(_sn[_k9])[:110]))
                                flush()
                            else:
                                _ch = []
                                for _k9 in _sn:
                                    if _pv.get(_k9) != _sn[_k9]:
                                        _ch.append('%s=%s' % (_k9, str(_sn[_k9])[:150]))
                                if _ch:
                                    lines.append('DIFF ' + ' ; '.join(_ch[:6]))
                                    flush()
                                _gw_seen['snapd'] = _sn
                            # 速度列单独盯：若减速是改 FairGhostInfoList[i][1]，
                            # 这里会立刻出现 SPDDIFF
                            try:
                                _fg9 = getattr(sc, 'FairGhostInfoList', None)
                                if type(_fg9) is list:
                                    _cur9 = {}
                                    for _i9 in range(min(len(_fg9), 40)):
                                        try:
                                            _cur9[_i9] = (int(_fg9[_i9][0]),
                                                          round(float(_fg9[_i9][1]), 4),
                                                          len(_fg9[_i9]))
                                        except Exception:
                                            pass
                                    _pv9 = _gw_seen.get('fgspd')
                                    if type(_pv9) is dict:
                                        _c9 = []
                                        for _i9, _v9 in _cur9.items():
                                            _o9 = _pv9.get(_i9)
                                            if _o9 is not None and _o9 != _v9:
                                                _c9.append('k%d:id %s->%s spd %s->%s n %s->%s'
                                                           % (_i9, _o9[0], _v9[0],
                                                              _o9[1], _v9[1],
                                                              _o9[2], _v9[2]))
                                        if _c9:
                                            lines.append('SPDDIFF ' + ' ; '.join(_c9[:6]))
                                            flush()
                                    _gw_seen['fgspd'] = _cur9
                            except Exception:
                                pass
                            # 道具参数也可能挂在 GhostWalkSingleton 上，同样差分一遍（限流 1s）
                            try:
                                if _gw_sing is not None and \
                                        (now - _gw_seen.get('ssnap_t', 0.0)) > 1.0:
                                    _gw_seen['ssnap_t'] = now
                                    _s2 = _gw_snap(_gw_sing)
                                    _p2 = _gw_seen.get('ssnapd')
                                    if _p2 is None:
                                        _gw_seen['ssnapd'] = _s2
                                        lines.append('SSNAP n=%d keys=%s'
                                                     % (len(_s2),
                                                        ','.join(sorted(_s2))[:2500]))
                                        flush()
                                    else:
                                        _c2 = [k for k in _s2 if _p2.get(k) != _s2[k]]
                                        if _c2:
                                            lines.append('SDIFF ' + ' ; '.join(
                                                '%s=%s' % (k, str(_s2[k])[:150])
                                                for k in _c2[:6]))
                                            flush()
                                        _gw_seen['ssnapd'] = _s2
                            except Exception:
                                pass
                    except Exception:
                        pass
                    # 3a2d) 道具/状态监控。这些字段都只在 dir() 里（__dict__ 没有），
                    # 差分永远看不到，所以单独按值变化打点。
                    #   all_buff              全场生效的道具 buff，如 {'bingdong': 1}
                    #   EffectGhostDict       槽位 -> 实时速度，单只减速/冰冻应该体现在这
                    #   FairModelSpeedFactor  全场速度系数
                    try:
                        _wkb = getattr(sc, 'IsWalkStart', False)
                        if _wkb and (now - _gw_seen.get('bt', 0.0)) > 0.4:
                            _gw_seen['bt'] = now
                            _bn = ('all_buff', 'BuffDict', 'FairModelSpeedFactor',
                                   'EffectGhostDict', 'FairModelIndexToSpeed',
                                   'CatchRateFactor', 'ThrowBeanSpeedFactor',
                                   'BeanHitRate', 'get_buff')
                            _parts = []
                            for _n in _bn:
                                try:
                                    _v = getattr(sc, _n, None)
                                except Exception:
                                    _v = None
                                _parts.append('%s=%s' % (_n, str(_v)[:150]))
                            _sgn = ' | '.join(_parts)
                            if _gw_seen.get('bsig') != _sgn:
                                _gw_seen['bsig'] = _sgn
                                lines.append('BUFF ' + _sgn)
                                flush()
                    except Exception:
                        pass
                    # 3a2e) 飞行道具：只按运动特征认（y 在浮动），不按固定 y 值筛，
                    # 因为窗口能改大小，道具浮动幅度又大、可能贴近式神头顶。
                    try:
                        if (now - _gw_seen.get('ft_t', 0.0)) > 1.0:
                            _gw_seen['ft_t'] = now
                            _fl = _gw_floaters(dump=True)
                            # 类型配对：all_buff 是本局「已生成」的道具计数
                            # （实测冰冻道具还在飞、BuffDict 还是空时它就已经记上了）。
                            # 新 gid 出现的那一拍，与上一拍的差集就是刚生成的那个类型。
                            _ab2 = {}
                            try:
                                _abv = getattr(sc, 'all_buff', None)
                                if type(_abv) is dict:
                                    _ab2 = dict(_abv)
                            except Exception:
                                pass
                            _abp = _gw_seen.get('abp')
                            if type(_abp) is not dict:
                                _abp = {}
                            _add = [k for k in _ab2 if _ab2[k] > _abp.get(k, 0)]
                            _gw_seen['abp'] = _ab2
                            # all_buff 每次 +1 就是「又生成了一个道具」，和 gid 出现顺序一一对应。
                            # 但两边时序会差一两拍（实测 all_buff 有滞后），所以用双向队列补：
                            #   key 先到 → 入队，等下一个新 gid 领走
                            #   gid 先到 → 记空并挂进 untyped，等下一个 key 补上
                            _gm = _gw_seen.get('gidmap')
                            if type(_gm) is not dict:
                                _gm = {}
                            _q = _gw_seen.get('qkeys')
                            if type(_q) is not list:
                                _q = []
                            _un = _gw_seen.get('untyped')
                            if type(_un) is not list:
                                _un = []
                            for _k12 in _add:
                                if _un:
                                    _gm[_un.pop(0)] = _k12
                                else:
                                    _q.append(_k12)
                            for _x12, _y12, _g12, _a12, _o12 in _fl:
                                if _g12 in _gm:
                                    continue
                                if _q:
                                    _gm[_g12] = _q.pop(0)
                                else:
                                    _gm[_g12] = ''
                                    _un.append(_g12)
                            _gw_seen['gidmap'] = _gm
                            _gw_seen['qkeys'] = _q
                            _gw_seen['untyped'] = _un
                            lines.append('FLOAT n=%d add=%s'
                                         % (len(_fl), ','.join(_add)))
                            for _x12, _y12, _g12, _a12, _o12 in _fl[:12]:
                                lines.append('   F %.1f,%.1f gid=%s dy=%.1f type=%s'
                                             % (_x12, _y12, _g12, _a12,
                                                _gm.get(_g12, '?')))
                            flush()
                            if _gw_seen.get('ndump'):
                                for _dl in _gw_seen['ndump']:
                                    lines.append(_dl)
                                _gw_seen['ndump'] = None
                                flush()
                            _ip = os.path.join(os.path.dirname(out), 'gw_itempos.txt')
                            _iq = _ip + '.tmp'
                            _fi = open(_iq, 'w')
                            _li9 = []
                            for _x12, _y12, _g12, _a12, _o12 in _fl:
                                # 按速度预判：道具在往左飘、上下浮动，豆子还有飞行时间，
                                # 直接点当前位置必然偏右偏下。0.30s 是实测比较合适的提前量。
                                _pv13 = _gw_seen.get('ftrack') or {}
                                _vt13 = _pv13.get(_g12) if type(_pv13) is dict else None
                                _vx13 = _vt13[5] if _vt13 and len(_vt13) > 5 else 0.0
                                _vy13 = _vt13[6] if _vt13 and len(_vt13) > 6 else 0.0
                                # 攻速 0.7s 一次 + 数据 0.1s + 偶发全堆扫描，落点会明显落后。
                                # x 按 0.65s 预判（道具稳定左移），y 只给 0.25s —— 浮动方向会翻转。
                                try:
                                    _qx12 = _x12 + _vx13 * 0.65
                                    _qy12 = _y12 + _vy13 * 0.25
                                except Exception:
                                    _qx12, _qy12 = _x12, _y12
                                _li9.append((_qx12, _qy12, _gm.get(_g12, '')))
                                _fi.write('%.1f|%.1f|%s\n'
                                          % (_x12, _y12, _gm.get(_g12, '')))
                            _fi.close()
                            _gw_seen['li'] = _li9
                            try:
                                os.remove(_ip)
                            except Exception:
                                pass
                            os.rename(_iq, _ip)
                    except Exception as _e13:
                        lines.append('FLOATERR %s' % str(_e13)[:150])
                        flush()
                    except Exception:
                        pass
                    # 3a3) 行走状态标量
                    try:
                        scal = {}
                        for nm4 in ('AliveGhostNum', 'BornGhostNum', 'TotalBeanNum',
                                    'IsWalkStart', 'GameOver', 'END_AMMO_OUT', 'END_TIME_OUT'):
                            v = getattr(sc, nm4, None)
                            if type(v) in (int, float, bool):
                                scal[nm4] = v
                        sig4 = str(sorted(scal.items()))
                        if _gw_seen.get('scal') != sig4:
                            _gw_seen['scal'] = sig4
                            lines.append('STATE %s' % scal)
                            flush()
                    except Exception:
                        pass
                    # 3a4) 三张关键表 + 坐标标量：EffectGhostInfoList / FairGhostInfoList / ChoosenModelList
                    for nm5 in ('EffectGhostInfoList', 'FairGhostInfoList', 'ChoosenModelList'):
                        try:
                            L = getattr(sc, nm5, None)
                            if type(L) is not list:
                                continue
                            nl = len(L)
                            k5 = 'L_' + nm5
                            if _gw_seen.get(k5) == nl:
                                continue
                            _gw_seen[k5] = nl
                            lines.append('%s n=%d' % (nm5, nl))
                            if nl > 0 and nm5 == 'FairGhostInfoList' and nl <= 40:
                                for ii in range(nl):
                                    try:
                                        lines.append('   F[%d] = %s' % (ii, str(L[ii])[:70]))
                                    except Exception:
                                        pass
                            if nl > 0:
                                e0 = L[0]
                                cls0 = type(e0).__name__
                                lines.append('   [0] cls=%s' % cls0)
                                if type(e0) is dict:
                                    for k in list(e0.keys())[:22]:
                                        try:
                                            v = e0[k]
                                            if type(v) in SAFE:
                                                lines.append('      %s = %s' % (k, str(v)[:70]))
                                            else:
                                                lines.append('      %s : %s' % (k, type(v).__name__))
                                        except Exception:
                                            pass
                                elif cls0 in SAFE:
                                    lines.append('      value=%s' % str(e0)[:90])
                                else:
                                    d5 = getattr(e0, '__dict__', None)
                                    if type(d5) is dict:
                                        for k in list(d5.keys())[:34]:
                                            try:
                                                v = d5[k]
                                                if type(v) in SAFE:
                                                    lines.append('      %s = %s' % (k, str(v)[:70]))
                                                else:
                                                    lines.append('      %s : %s' % (k, type(v).__name__))
                                            except Exception:
                                                pass
                                # 前 6 个元素都打出来，便于判断含义
                                for ii in range(1, min(nl, 6)):
                                    try:
                                        ei = L[ii]
                                        if type(ei) in SAFE:
                                            lines.append('   [%d] = %s' % (ii, str(ei)[:80]))
                                        else:
                                            lines.append('   [%d] cls=%s' % (ii, type(ei).__name__))
                                    except Exception:
                                        pass
                            flush()
                        except Exception:
                            pass
                    # 3a3b) 命中统计：hitCount 就是「是否砸中」的权威计数
                    try:
                        st2 = {}
                        for nm7 in ('hitCount', 'luckyHitCount', 'throwCount', 'noHitBean',
                                    'getAmmoCount', 'fakePlayerThrowNum', 'deltaTime', 'endTime'):
                            v = getattr(sc, nm7, None)
                            if type(v) in (int, float, bool):
                                st2[nm7] = v
                        sig8 = str(sorted(st2.items()))
                        if _gw_seen.get('stats') != sig8:
                            _gw_seen['stats'] = sig8
                            lines.append('STATS %s' % st2)
                            flush()
                    except Exception:
                        pass
                    # 3a3b3) 按出生序号算每只的精确世界坐标（幽灵按 born 顺序编号）
                    try:
                        bornN = getattr(sc, 'BornGhostNum', 0)
                        if type(bornN) is int and bornN > 0:
                            fg = getattr(sc, 'FairGhostInfoList', None)
                            sv = _vecnum(getattr(sc, 'EffectGhostStartPos', None))
                            ev = _vecnum(getattr(sc, 'EffectGhostEndPos', None))
                            # 全场速度系数：FairModelSpeedFactor 是游戏自己的减速倍率。
                            # 实测减速时 =0.5、恢复时 =1.0，冰冻应为 0。
                            _mul_all = 1.0
                            try:
                                _fm9 = getattr(sc, 'FairModelSpeedFactor', None)
                                if type(_fm9) in (int, float) and 0.0 <= _fm9 <= 2.0:
                                    _mul_all = float(_fm9)
                            except Exception:
                                pass
                            _gw_seen['mulall'] = _mul_all
                            # 有效时间轴：每帧只推进 dt×倍率。减速时它走得慢，
                            # 冰冻时它停住，prog 和位置自然跟着对，不用事后修正。
                            _efft = _gw_seen.get('efft', 0.0)
                            _lastt = _gw_seen.get('efft_t', 0.0)
                            if _lastt > 0.0:
                                _dt9 = now - _lastt
                                if 0.0 < _dt9 < 2.0:
                                    _efft += _dt9 * _mul_all
                            _gw_seen['efft'] = _efft
                            _gw_seen['efft_t'] = now
                            # 换局检测：born 计数回退说明上一局已结束。
                            # 出生表必须清空重来，否则新局沿用上一局的时间戳，
                            # 算出的存活秒数是几十秒、进度直接顶到 1，点击点会一直偏。
                            if bornN < _gw_seen.get('bornlast', 0) - 2:
                                _gw_born_t.clear()
                                _gw_eff_born.clear()
                                _gw_first_f1.clear()
                                _gw_seen['bornlast'] = 0
                                _gw_seen['psig'] = None
                                _gw_seen['bh'] = []      # 出生节奏历史不能跨局用
                                lines.append('BORN 新局重置 bornN=%d' % bornN)
                                flush()
                            # 出生时刻登记：必须放在 fg 之后，首次接入要用速度表反推
                            if _gw_seen.get('bornlast', 0) == 0 and bornN > 1:
                                # 首次接入（任务在行走中途才开始）：
                                # 已在场的那批没有出生记录。按「在场数 + 单只走完全程时长」
                                # 反推出场间隔，越靠后的序号出生越晚。
                                # 否则它们会被当成同一刻出生，位置全挤在起点，永远砸不到。
                                _avg = 0.025
                                try:
                                    _ss = [float(fg[i][1])
                                           for i in range(1, min(bornN, 36) + 1)]
                                    if _ss:
                                        _avg = sum(_ss) / len(_ss)
                                except Exception:
                                    pass
                                # 实测：式神从进入可观测区到走出左侧约 8 秒。
                                # fi[1] 推出来是 40 秒（差 5 倍），绝对单位不可用，只留相对差异。
                                _T = 8.0
                                try:
                                    _alive = int(getattr(sc, 'AliveGhostNum', bornN) or bornN)
                                except Exception:
                                    _alive = bornN
                                _iv = _T / max(1, min(_alive, bornN))
                                for k in range(1, bornN + 1):
                                    _gw_born_t[k] = now - (bornN - k) * _iv
                                    _gw_eff_born[k] = _efft - (bornN - k) * _iv
                                _gw_seen['bornlast'] = bornN
                                lines.append('BORN 首次接入 bornN=%d alive=%d T=%.1fs iv=%.2fs'
                                             % (bornN, _alive, _T, _iv))
                                flush()
                            elif _gw_seen.get('bornlast') != bornN:
                                # born 从 b 涨到 b+1 时，第 b+1 只出生
                                prev = _gw_seen.get('bornlast', 0)
                                if bornN > prev and (bornN - prev) <= 20:
                                    for k in range(prev + 1, bornN + 1):
                                        _gw_born_t.setdefault(k, now)
                                        _gw_eff_born.setdefault(k, _efft)
                                _gw_seen['bornlast'] = bornN
                            if type(fg) is list and isinstance(sv, tuple) and isinstance(ev, tuple):
                                span = ev[0] - sv[0]
                                # 全程时长固定 8 秒（用户实测：式神从进入可观测区到走出左侧约 8s）。
                                # 之前试过用「出生间隔 × 在场数」自动标定，但 AliveGhostNum 每掉一只
                                # T 就从 10.5 跳到 9.0，prog 跟着跳，x 一顿一顿的，反而更差。
                                _avgspd = _gw_seen.get('avgspd', 0.025)
                                try:
                                    if not _gw_seen.get('avgspd'):
                                        _ss2 = [float(fg[i][1])
                                                for i in range(1, min(bornN, 36) + 1)]
                                        if _ss2:
                                            _avgspd = sum(_ss2) / len(_ss2)
                                            _gw_seen['avgspd'] = _avgspd
                                except Exception:
                                    pass
                                _T = 8.0
                                # 已收服的 id：这些已经砸掉并从场上消失，
                                # 不再出现在目标表里，否则脚本会对着空位一直砸。
                                try:
                                    _rwv = getattr(_gw_sing if _gw_sing is not None else sc,
                                                   'rewardHeroList', None)
                                    _rwset = set(int(x) for x in (_rwv or []))
                                except Exception:
                                    _rwset = set()
                                out2 = []
                                _lts = []
                                try:
                                    _gw_seen['fmpcache'] = getattr(sc, 'FairModelPosDict', None)
                                except Exception:
                                    _gw_seen['fmpcache'] = None
                                # 在场集合：EffectGhostInfoList 是「当前屏幕上真实存在的槽位」，
                                # 在场集合仅用于日志核对：EffectGhostInfoList 实测只有 6 项，
                                # 是「显示槽位」而不是全部在场者（BornGhostNum 可到 36），
                                # 用它过滤会误杀，所以不做过滤。
                                present_ids = None
                                try:
                                    _egi2 = getattr(sc, 'EffectGhostInfoList', None)
                                    if type(_egi2) is list and len(_egi2) > 0:
                                        present_ids = set()
                                        for _x in _egi2:
                                            try:
                                                present_ids.add(int(fg[_x][0]))
                                            except Exception:
                                                pass
                                except Exception:
                                    present_ids = None
                                if present_ids is not None:
                                    _sigp = ','.join(str(x) for x in sorted(present_ids))
                                    if _gw_seen.get('psig') != _sigp:
                                        _gw_seen['psig'] = _sigp
                                        lines.append('PRESENT %s' % _sigp)
                                        flush()
                                for k in range(1, bornN + 1):
                                    t_k = _gw_born_t.get(k)
                                    if t_k is None:
                                        continue
                                    hid = -1
                                    spd = 0.025
                                    try:
                                        fi = fg[k]
                                        hid = fi[0]
                                        spd = float(fi[1])
                                    except Exception:
                                        pass
                                    if _rwset and hid > 0 and int(hid) in _rwset:
                                        continue      # 已收服，不在场
                                    age = _efft - _gw_eff_born.get(k, _efft)
                                    # 该浮点可能是「速度」也可能是「当前进度」：
                                    # 同一序号上它若随时间增大，就是进度，直接用。
                                    f1 = 0.0
                                    try:
                                        f1 = float(fi[1])
                                    except Exception:
                                        f1 = spd
                                    first = _gw_first_f1.setdefault(k, f1)
                                    if f1 > first + 0.02 or f1 > first * 1.15:
                                        prog = f1
                                    elif _T > 1.5:
                                        # age 从「出生」算，但式神出生点在屏幕右侧外，
                                        # 走进画面还要约 1 秒。不减掉这段，prog 会系统性偏大，
                                        # 落点一直压在式神左边 —— 这就是之前砸不中的主因。
                                        prog = ((age - 1.0) / _T) * (spd / max(1e-6, _avgspd))
                                    else:
                                        prog = age * spd
                                    if prog >= 1.0:
                                        # age 用的是「有效时间」，减速时它走得慢、冰冻时停住，
                                        # 所以能算出 prog>=1 就是真的走完了，不需要再留余量。
                                        continue
                                    if prog < 0.0:
                                        prog = 0.0
                                    wx = sv[0] + span * prog
                                    if hid > 0:
                                        _fmpx = 0.0
                                        try:
                                            _fmpa = _gw_seen.get('fmpcache')
                                            _pp = _fmpa.get(k - 1) if type(_fmpa) is dict else None
                                            if _pp is not None:
                                                for _kk in ('x', 'getX', 'X'):
                                                    _vv = getattr(_pp, _kk, None)
                                                    if _vv is None:
                                                        continue
                                                    _fmpx = float(_vv() if callable(_vv) else _vv)
                                                    break
                                                if not _fmpx:
                                                    _fmpx = float(_pp[0])
                                        except Exception:
                                            _fmpx = 0.0
                                        _lts.append((hid, prog, age, _mul_all, _fmpx))
                                    out2.append('%d/%d/%.1f/%.1f/%.4f/%.3f'
                                                % (k, hid, age, wx, spd, prog))
                                _gw_seen['lt'] = _lts
                                lines.append('POS ' + ' | '.join(out2))
                                flush()
                                # 供点击使用：id|进度|存活秒数|速度倍率
                                # 速度倍率 1.0=正常，<1 减速，0 冰冻。脚本按它缩放提前量，
                                # 冰冻时原地砸（不预判）。倍率表目前为空，等道具字段确认后填入。
                                try:
                                    tp = os.path.join(os.path.dirname(out), 'gw_targets.txt')
                                    tq = tp + '.tmp'
                                    fwt = open(tq, 'w')
                                    for item in out2:
                                        f2 = item.split('/')
                                        if len(f2) >= 6:
                                            fwt.write('%s|%s|%s|%.3f\n'
                                                      % (f2[1], f2[5], f2[2], _mul_all))
                                    fwt.close()
                                    try:
                                        os.remove(tp)
                                    except Exception:
                                        pass
                                    os.rename(tq, tp)   # 原子替换，避免脚本读到半截文件
                                except Exception:
                                    pass
                    except Exception:
                        pass
                    # 3a3c) 逐只换算世界坐标：x = start + (end-start) * (已走时间 * 速度)
                    try:
                        egi = getattr(sc, 'EffectGhostInfoList', None)
                        if type(egi) is list and len(egi) > 0:
                            sv = _vecnum(getattr(sc, 'EffectGhostStartPos', None))
                            ev = _vecnum(getattr(sc, 'EffectGhostEndPos', None))
                            if isinstance(sv, tuple) and isinstance(ev, tuple):
                                # 按「槽位+序号」记录出生：槽位复用换人时才能拿到真实年龄
                                for slot, idx in enumerate(egi):
                                    if (slot, idx) not in _gw_birth:
                                        _gw_birth[(slot, idx)] = now
                                parts = []
                                for slot, idx in enumerate(egi):
                                    age = now - _gw_birth.get((slot, idx), now)
                                    hid = -1
                                    spd = 0.025
                                    try:
                                        fi = sc.FairGhostInfoList[idx]
                                        hid = fi[0]
                                        spd = float(fi[1])
                                    except Exception:
                                        pass
                                    prog = age * spd
                                    if prog > 1.0:
                                        prog = 1.0
                                    wx = sv[0] + (ev[0] - sv[0]) * prog
                                    wy = sv[1] + (ev[1] - sv[1]) * prog
                                    parts.append('s%d:%d/%d/%.1fs/%.3f/(%.1f,%.1f)' % (slot, idx, hid, age, prog, wx, wy))
                                lines.append('WALK ' + ' | '.join(parts))
                                flush()
                    except Exception:
                        pass
                    # 3a3d) 相机类型与方法：找世界坐标→屏幕坐标的接口
                    if not _gw_seen.get('camdump'):
                        _gw_seen['camdump'] = 1
                        try:
                            cam = getattr(sc, 'currentCamera', None)
                            cd = getattr(type(cam), '__dict__', None)
                            mm = []
                            if type(cd) is dict:
                                mm = [k for k in cd.keys()
                                      if any(t in k.lower() for t in
                                             ('screen', 'world', 'project', 'pos', 'convert', 'ray', 'view'))]
                            lines.append('CAM cls=%s methods=%s' % (
                                type(cam).__name__, ','.join(mm)[:400]))
                            flush()
                        except Exception:
                            pass
                    # 3a4b) 所有非空容器：找存放 model 节点的字段
                    try:
                        attrs = []
                        for k in sorted(sc.__dict__.keys()):
                            try:
                                v = sc.__dict__[k]
                            except Exception:
                                continue
                            tv = type(v)
                            if tv is dict or tv is list:
                                n = len(v)
                                if n > 0:
                                    try:
                                        f = v[list(v.keys())[0]] if tv is dict else v[0]
                                        fc = type(f).__name__
                                    except Exception:
                                        fc = '?'
                                    attrs.append('%s:%s:%d:%s' % (k, tv.__name__, n, fc))
                        sig6 = '|'.join(attrs)
                        if _gw_seen.get('attrs') != sig6:
                            _gw_seen['attrs'] = sig6
                            lines.append('ATTRS n=%d' % len(attrs))
                            for a in attrs[:45]:
                                lines.append('   A ' + a)
                            flush()
                    except Exception:
                        pass
                    # 3a5) 坐标/方向标量：变化就记，每轮最多 8 次
                    try:
                        pd = []
                        for nm6 in ('EffectGhostStartPos', 'EffectGhostEndPos', 'EffectGhostMoveDir',
                                    'CameraWalkPos', 'CameraGamblePos', 'FairMoveDir'):
                            v = getattr(sc, nm6, None)
                            if v is None:
                                continue
                            nv = _vecnum(v)
                            pd.append('%s=%s' % (nm6, str(nv) if nv is not None else type(v).__name__))
                        if pd:
                            sig7 = ' | '.join(pd)
                            if _gw_seen.get('possig') != sig7 and posn < 8:
                                posn += 1
                                _gw_seen['possig'] = sig7
                                lines.append('POSV ' + sig7)
                                flush()
                    except Exception:
                        pass
                    # 3b) 原生场景子节点数量与名字（式神可能是纯 model 节点）
                    try:
                        ch = sc._scene.getChildren()
                        nch = len(ch)
                        if _gw_seen.get('child') != nch:
                            _gw_seen['child'] = nch
                            nm2 = []
                            for c in ch[:14]:
                                try:
                                    nm2.append(c.getName())
                                except Exception:
                                    nm2.append('?')
                            lines.append('CHILD n=%d names=%s' % (nch, nm2))
                            flush()
                    except Exception as e:
                        if _gw_seen.get('child') is None:
                            _gw_seen['child'] = -1
                            lines.append('CHILD err %s' % str(e)[:80])
                            flush()
                    # 3c) 单例 game 与 gameState
                    try:
                        if _gw_sing is not None:
                            gs = getattr(_gw_sing, 'gameState', -1)
                            g = getattr(_gw_sing, 'game', None)
                            gn = len(g) if type(g) is dict else -1
                            if _gw_seen.get('gs') != (gs, gn):
                                _gw_seen['gs'] = (gs, gn)
                                lines.append('SING gs=%s game_n=%s' % (gs, gn))
                                if type(g) is dict and gn > 0:
                                    lines.append('   game keys=%s' % str(list(g.keys())[:24]))
                                    for k in list(g.keys())[:12]:
                                        try:
                                            lines.append('   game[%s] : %s' % (k, type(g[k]).__name__))
                                        except Exception:
                                            pass
                                flush()
                    except Exception:
                        pass
                cnt = {}
                for nm in ('monsterEntities', 'heroEntities', 'npcEntities', 'entities'):
                    v = getattr(sc, nm, None)
                    if type(v) is dict:
                        cnt[nm] = len(v)
                tot = sum(cnt.values())
                if tot != best:
                    best = tot
                    lines.append('t=%.1f total=%d %s' % (now - t0, tot, cnt))
                    flush()
                if tot > 0 and not dumped:
                    dumped = True
                    try:
                        open(marker, 'w').close()
                    except Exception:
                        pass
                    for nm in ('monsterEntities', 'heroEntities', 'entities'):
                        d = getattr(sc, nm, None)
                        if type(d) is dict and len(d) > 0:
                            ks = list(d.keys())
                            lines.append('CONTAINER %s n=%d keys=%s' % (nm, len(ks), str(ks[:8])))
                            ent = d[ks[0]]
                            lines.append('ENTITY cls=%s' % type(ent).__name__)
                            dd = getattr(ent, '__dict__', None)
                            if type(dd) is dict:
                                for kk in list(dd.keys())[:70]:
                                    try:
                                        v = dd[kk]
                                        tn2 = type(v).__name__
                                        if tn2 in SAFE:
                                            lines.append('   %s : %s = %s' % (kk, tn2, str(v)[:70]))
                                        else:
                                            lines.append('   %s : %s' % (kk, tn2))
                                    except Exception:
                                        pass
                            cd = getattr(type(ent), '__dict__', None)
                            if type(cd) is dict:
                                cf = [k for k in cd.keys() if not k.startswith('__')]
                                lines.append('cls_fields=' + ','.join(cf)[:900])
                                mm = [m for m in cf if any(t2 in m.lower() for t2 in
                                      ('pos', 'screen', 'world', 'hit', 'catch', 'state',
                                       'click', 'size', 'node', 'move'))]
                                lines.append('cls_methods=' + ','.join(mm)[:500])
                            break
                    try:
                        em = getattr(sc, 'entityMap', None)
                        if type(em) is dict and len(em) > 0:
                            k0 = list(em.keys())[0]
                            inner = em[k0]
                            lines.append('entityMap n=%d keys=%s' % (len(em), str(list(em.keys())[:6])))
                            if type(inner) is dict:
                                lines.append('entityMap[%s] keys=%s' % (k0, str(list(inner.keys())[:24])))
                            elif type(inner) is list:
                                lines.append('entityMap[%s] list n=%d elemcls=%s' % (
                                    k0, len(inner), ','.join(type(x).__name__ for x in inner[:6])))
                    except Exception:
                        pass
                    for nm in ('ChooseGhostList', 'ResultGhostList', 'RewardList'):
                        try:
                            v = getattr(sc, nm, None)
                            if type(v) is list:
                                lines.append('LIST %s n=%d elemcls=%s' % (
                                    nm, len(v), ','.join(type(x).__name__ for x in v[:6])))
                        except Exception:
                            pass
                    flush()
                for nm in ('ResultGhostList', 'RewardList'):
                    try:
                        v = getattr(sc, nm, None)
                        if type(v) is list:
                            cur = len(v)
                            if seen.get(nm, -1) != cur:
                                seen[nm] = cur
                                lines.append('t=%.1f %s n=%d' % (now - t0, nm, cur))
                                flush()
                    except Exception:
                        pass
                if (now - last_state) > 1.0:
                    last_state = now
                    try:
                        if _gw is not None:
                            _gw_poll(state)
                    except Exception:
                        pass
                    # FairModelPosDict / FairModelDict：长度 33~36，和式神数量对得上。
                    # 如果 value 是坐标，落点就能直接用真实位置，不再靠 prog 推算。
                    try:
                        if not _gw_seen.get('fmp1'):
                            _fmp1 = getattr(sc, 'FairModelPosDict', None)
                            if type(_fmp1) is dict and _fmp1:
                                _gw_seen['fmp1'] = 1
                                _it1 = list(_fmp1.items())[:4]
                                lines.append('FMP n=%d sample=%s'
                                             % (len(_fmp1), str(_it1)[:400]))
                                flush()
                    except Exception:
                        pass
                    # 持续采样模型位置与索引映射：FairModelPosDict 的 value 是 3D 坐标，
                    # FairModelIndexDict 大概率是「槽位 -> heroId」，两者合起来才能定位每只。
                    try:
                        if (now - _gw_seen.get('fmpt', 0.0)) > 3.0:
                            _gw_seen['fmpt'] = now
                            _fmp3 = getattr(sc, 'FairModelPosDict', None)
                            _fmi3 = getattr(sc, 'FairModelIndexDict', None)
                            if type(_fmp3) is dict and _fmp3:
                                lines.append('FMP n=%d %s'
                                             % (len(_fmp3), str(list(_fmp3.items())[:4])[:320]))
                                # 顺便配对：FMI[heroId] = 槽位 → FMP[槽位] = 3D 坐标
                                if type(_fmi3) is dict and _fmi3:
                                    _pr3 = []
                                    for _h3, _s3 in list(_fmi3.items())[:8]:
                                        _p3 = _fmp3.get(_s3)
                                        if _p3 is None:
                                            continue
                                        _x3 = None
                                        for _k3 in ('x', 'getX', 'X'):
                                            try:
                                                _v3 = getattr(_p3, _k3, None)
                                                if _v3 is None:
                                                    continue
                                                _v3 = _v3() if callable(_v3) else _v3
                                                _x3 = float(_v3)
                                                break
                                            except Exception:
                                                _x3 = None
                                        if _x3 is None:
                                            try:
                                                _x3 = float(_p3[0])
                                            except Exception:
                                                _x3 = None
                                        if _x3 is None:
                                            if not _gw_seen.get('v3log'):
                                                _gw_seen['v3log'] = 1
                                                lines.append('V3 cls=%s dir=%s'
                                                             % (type(_p3).__name__,
                                                                [n for n in dir(_p3)
                                                                 if not n.startswith('_')][:24]))
                                            continue
                                        try:
                                            _pr3.append('%d:s%d x=%.1f'
                                                        % (int(_h3), int(_s3), _x3))
                                        except Exception as _pe3:
                                            if not _gw_seen.get('pe3'):
                                                _gw_seen['pe3'] = 1
                                                lines.append('PERR %s h=%r s=%r'
                                                             % (str(_pe3)[:60], _h3, _s3))
                                    if _pr3:
                                        lines.append('PAIR ' + ' | '.join(_pr3))
                            # 名单顺序配对：FairGhostInfoList 是有序名单，
                            # 如果它的下标就是 FairModelPosDict 的 key，就不用再绕 FMI。
                            try:
                                _fgl3 = getattr(sc, 'FairGhostInfoList', None)
                                if type(_fgl3) in (list, tuple) and _fgl3 \
                                        and type(_fmp3) is dict and _fmp3:
                                    _pr5 = []
                                    for _i5 in range(min(36, len(_fgl3))):
                                        _it5 = _fgl3[_i5]
                                        _h5 = 0
                                        try:
                                            _h5 = int(_it5[0]) if _it5 else 0
                                        except Exception:
                                            _h5 = 0
                                        _p5 = _fmp3.get(_i5)
                                        if _p5 is None:
                                            _pr5.append('%d:h%d:nil' % (_i5, _h5))
                                            continue
                                        _x5 = None
                                        for _k5 in ('x', 'getX', 'X'):
                                            try:
                                                _v5 = getattr(_p5, _k5, None)
                                                if _v5 is None:
                                                    continue
                                                _v5 = _v5() if callable(_v5) else _v5
                                                _x5 = float(_v5)
                                                break
                                            except Exception:
                                                _x5 = None
                                        if _x5 is None:
                                            try:
                                                _x5 = float(_p5[0])
                                            except Exception:
                                                _x5 = None
                                        if _x5 is None:
                                            _pr5.append('%d:h%d:noX' % (_i5, _h5))
                                        else:
                                            _pr5.append('%d:h%d:%.0f' % (_i5, _h5, _x5))
                                    lines.append('PAIR2 ' + ' '.join(_pr5[:12]))
                            except Exception as _e5:
                                if not _gw_seen.get('p2e'):
                                    _gw_seen['p2e'] = 1
                                    lines.append('PAIR2ERR %s' % str(_e5)[:100])
                            if type(_fmi3) is dict and _fmi3:
                                lines.append('FMI n=%d %s'
                                             % (len(_fmi3), str(list(_fmi3.items())[:6])[:320]))
                            flush()
                    except Exception:
                        pass
                    # FairModelDict 的 key 差集：砸中/离场都会少一项，少的是谁就是答案
                    try:
                        _fmd2 = getattr(sc, 'FairModelDict', None)
                        if type(_fmd2) is dict:
                            _k2 = set(_fmd2.keys())
                            _p2 = _gw_seen.get('fmdprev')
                            if _p2 is not None and _p2 != _k2:
                                lines.append('FMD gone=%s new=%s'
                                             % (sorted(_p2 - _k2)[:6],
                                                sorted(_k2 - _p2)[:6]))
                                flush()
                                _gw_seen['fmdprev'] = _k2
                            elif _p2 is None:
                                _gw_seen['fmdprev'] = _k2
                                lines.append('FMD init n=%d keys=%s'
                                             % (len(_k2), sorted(_k2)[:8]))
                                flush()
                    except Exception:
                        pass
                    # 容器长度差分：砸中时哪个 list/dict 变了，那里就是「当前已砸到」的暂存区。
                    # RewardList 是结算时一次性填的，中间肯定还有一个随砸中增长的容器。
                    try:
                        _sc16 = {}
                        for _n16 in dir(sc):
                            if _n16.startswith('_'):
                                continue
                            try:
                                _v16 = getattr(sc, _n16)
                            except Exception:
                                continue
                            if type(_v16) in (list, tuple, dict):
                                try:
                                    _sc16[_n16] = len(_v16)
                                except Exception:
                                    pass
                        _pv16 = _gw_seen.get('sc16prev')
                        _alv16 = int(getattr(sc, 'AliveGhostNum', 0) or 0)
                        _palv16 = _gw_seen.get('alv16prev')
                        if _pv16 is not None and _palv16 is not None and _alv16 < _palv16:
                            _dl16 = []
                            for _k16, _l16 in _sc16.items():
                                _o16 = _pv16.get(_k16)
                                if _o16 is not None and _o16 != _l16:
                                    _dl16.append('%s %d->%d' % (_k16, _o16, _l16))
                            if _dl16:
                                lines.append('DDIFF alive %d->%d | %s'
                                             % (_palv16, _alv16, ' ; '.join(_dl16[:8])))
                                flush()
                        _gw_seen['sc16prev'] = _sc16
                        _gw_seen['alv16prev'] = _alv16
                    except Exception:
                        pass
                    # 式神坐标探针：道具是 Node 挂的，式神如果也是 Node，
                    # 下半屏这批节点的坐标就是真实位置，能替掉现在不准的 prog 推算。
                    try:
                        if (now - _gw_seen.get('gnt', 0.0)) > 3.0:
                            _gw_seen['gnt'] = now
                            _gns = []
                            for _o16 in (_gw_seen.get('nodecache') or []):
                                try:
                                    _p16 = _gw_elem_pos(_o16)
                                except Exception:
                                    continue
                                if _p16 is None:
                                    continue
                                try:
                                    _x16 = float(_p16[0])
                                    _y16 = float(_p16[1])
                                except Exception:
                                    continue
                                if _y16 <= 520.0 or not (0.0 < _x16 < 4000.0):
                                    continue
                                _gns.append((_x16, _y16))
                            if _gns:
                                _gns.sort(key=lambda t: -t[0])
                                lines.append('GND n=%d %s'
                                             % (len(_gns),
                                                ' '.join('%.0f,%.0f' % t for t in _gns[:10])))
                                flush()
                    except Exception:
                        pass
                    # 砸中定位探针：场上少一只时，把 36 只的状态逐项 diff，
                    # 找出到底是哪一只的字段变了 —— 这是唯一能定位「砸的是谁」的线索。
                    try:
                        _alv15 = int(getattr(sc, 'AliveGhostNum', 0) or 0)
                        _fgv15 = list(getattr(sc, 'FairGhostInfoList', []) or [])
                        _pfg15 = _gw_seen.get('fgprev')
                        _palv15 = _gw_seen.get('alvprev')
                        if (_pfg15 is not None and _palv15 is not None
                                and _alv15 < _palv15 and len(_fgv15) == len(_pfg15)):
                            _chg15 = []
                            for _i15 in range(len(_fgv15)):
                                if _fgv15[_i15] != _pfg15[_i15]:
                                    _chg15.append('%d: %s -> %s'
                                                  % (_i15 + 1, _pfg15[_i15], _fgv15[_i15]))
                            lines.append('GHOSTDIFF alive %d->%d changed=%d'
                                         % (_palv15, _alv15, len(_chg15)))
                            for _c15 in _chg15[:8]:
                                lines.append('   G ' + _c15[:200])
                            flush()
                        _gw_seen['fgprev'] = _fgv15
                        _gw_seen['alvprev'] = _alv15
                        # RewardList 是否在行走中就实时增长？有的话它就是最准的
                        # 「砸到了谁」的来源，不用等结算。
                        _rl15 = list(getattr(sc, 'RewardList', []) or [])
                        if len(_rl15) != _gw_seen.get('rlprev', -1):
                            _gw_seen['rlprev'] = len(_rl15)
                            lines.append('REWARDLIST n=%d %s'
                                         % (len(_rl15), str(_rl15)[:180]))
                            flush()
                    except Exception:
                        pass
                    # 结算探针：不限 IsWalkStart，结算界面也要能看到碎片挂在哪
                    try:
                        if (now - _gw_seen.get('stt', 0.0)) > 2.0:
                            _gw_seen['stt'] = now
                            _sl = _gw_settle(sc, _gw_sing)
                            lines.append('SETTLE n=%d scene=%s'
                                         % (len(_sl), type(sc).__name__))
                            for _x14 in _sl[:40]:
                                lines.append('   W ' + _x14)
                            flush()
                    except Exception:
                        pass
                    # 行走状态落盘，供脚本侧读取：walk|born|alive|hit|throw|bean|slots
                    try:
                        stp = os.path.join(os.path.dirname(out), 'gw_stats.txt')
                        fhw = open(stp, 'w')
                        # 奖励列表才是「砸中/收服」的权威来源：hitCount 实测不涨，
                        # 但碎片确实入账，所以把 rewardHeroList 一并写出去。
                        # 碎片只认 RewardList：[[itemId, count, heroId], ...]
                        # rewardHeroList 在结算场景上压根不存在（实测全零）
                        rw = []
                        try:
                            _rl9 = getattr(sc, 'RewardList', None)
                            if _rl9:
                                for _it9 in _rl9:
                                    rw.append('%d:%d' % (int(_it9[2]), int(_it9[1])))
                            else:
                                _src2 = _gw_sing if _gw_sing is not None else sc
                                for _x9 in (getattr(_src2, 'rewardHeroList', []) or []):
                                    rw.append('%d:1' % int(_x9))
                        except Exception:
                            rw = []
                        _gw_seen['ls'] = (
                            1 if getattr(sc, 'IsWalkStart', False) else 0,
                            int(getattr(sc, 'BornGhostNum', 0) or 0),
                            int(getattr(sc, 'AliveGhostNum', 0) or 0),
                            int(getattr(sc, 'hitCount', 0) or 0),
                            int(getattr(sc, 'throwCount', 0) or 0),
                            int(getattr(sc, 'TotalBeanNum', 0) or 0),
                            rw)
                        fhw.write('%d|%d|%d|%d|%d|%d|%d|%d|%s' % (
                            1 if getattr(sc, 'IsWalkStart', False) else 0,
                            int(getattr(sc, 'BornGhostNum', 0) or 0),
                            int(getattr(sc, 'AliveGhostNum', 0) or 0),
                            int(getattr(sc, 'hitCount', 0) or 0),
                            int(getattr(sc, 'throwCount', 0) or 0),
                            int(getattr(sc, 'TotalBeanNum', 0) or 0),
                            len(getattr(sc, 'EffectGhostInfoList', []) or []),
                            len(rw),
                            ','.join(str(x) for x in rw[:12])))
                        fhw.close()
                    except Exception:
                        pass
        except Exception:
            lines.append('loop err %.1f %s' % (now - t0, traceback.format_exc()[:200]))
            flush()
        try:
            _ok14 = _gwLiveWrite(_gw_seen.get('lt') or [],
                                 _gw_seen.get('li') or [],
                                 _gw_seen.get('ls') or (0, 0, 0, 0, 0, 0, []))
            # 道具首次非空单独记一条：确认 type 真的写进共享内存了
            if _ok14 and _gw_seen.get('li') and not _gw_seen.get('liw1'):
                _gw_seen['liw1'] = 1
                lines.append('LIVEW items=%d types=%s'
                             % (len(_gw_seen['li']),
                                ','.join(str(x[2]) for x in _gw_seen['li'][:5])))
                flush()
            if not _gw_seen.get('lwlog') and (len(_gw_seen.get('lt') or [])
                                              or len(_gw_seen.get('li') or [])):
                _gw_seen['lwlog'] = 1
                lines.append('LIVEW ok=%s tg=%d items=%d rw=%d bean=%s err=%s'
                             % (_ok14, len(_gw_seen.get('lt') or []),
                                len(_gw_seen.get('li') or []),
                                len((_gw_seen.get('ls') or (0,0,0,0,0,0,[]))[6] or []),
                                (_gw_seen.get('ls') or (0,0,0,0,0,0,[]))[5],
                                _gw_seen.get('lwerr', '')))
                flush()
        except Exception as _e14:
            lines.append('LIVEW fail %s' % str(_e14)[:100])
            flush()
        time.sleep(0.1)
    lines.append('auto end %.1f' % (time.time() - t0))
    flush()
    return 'ok'


def _gw_cam(path):
    """摸清相机/模型的取坐标接口：有 worldToScreen 就能把世界坐标换成屏幕点。"""
    import traceback
    lines = []
    try:
        sc = _gw
        if sc is None:
            _gw_find()
            sc = _gw
        if sc is None:
            lines.append('NO SCENE')
        else:
            cam = getattr(sc, 'currentCamera', None)
            lines.append('cam cls=%s' % type(cam).__name__)
            cd = getattr(type(cam), '__dict__', None)
            if type(cd) is dict:
                keys = [k for k in cd.keys() if not k.startswith('_')]
                lines.append('cam attrs=' + ','.join(keys)[:700])
            dd = getattr(cam, '__dict__', None)
            if type(dd) is dict:
                for k in list(dd.keys())[:30]:
                    try:
                        v = dd[k]; t = type(v).__name__
                        val = str(v)[:50] if t in ('int', 'float', 'bool', 'str', 'tuple', 'list', 'NoneType') else ''
                        lines.append('   cam.%s : %s %s' % (k, t, val))
                    except Exception:
                        pass
            for f in ('worldToScreen', 'convertToScreen', 'getScreenPos', 'project', 'world_to_screen'):
                if hasattr(cam, f):
                    lines.append('CAM_HAS ' + f)
            for nm in ('sanOwnerModel', 'PlayerModel', 'FakePlayer0', 'FakePlayer1'):
                m = getattr(sc, nm, None)
                if m is None:
                    continue
                lines.append('%s cls=%s' % (nm, type(m).__name__))
                mc = getattr(type(m), '__dict__', None)
                if type(mc) is dict:
                    keys = [k for k in mc.keys() if not k.startswith('_')]
                    lines.append('   attrs=' + ','.join(keys)[:500])
                for f in ('getWorldPosition', 'getPosition', 'getScreenPosition', 'worldPosition', 'position', 'getNode'):
                    if hasattr(m, f):
                        lines.append('   HAS ' + f)
    except Exception:
        lines.append(traceback.format_exc())
    try:
        fh = open(path, 'w')
        fh.write('\n'.join(lines))
        fh.close()
    except Exception:
        pass
    return 'ok'

def _gw_probe(path):
    # 手动触发（gw_probe.bat）：直接复用 _gw_auto 采 8 秒，
    # 走路中双击即可，避免单点采样刚好错过实体生成。
    import os
    d = os.path.dirname(path)
    return _gw_auto(path, os.path.join(d, 'gw_state.txt'), 8,
                    os.path.join(d, 'stop_watch.flag'))

)PY";

    // ---- 六道之门浮岛扫描（按需，由 _ld_tick 触发）----
    // 与 qtTest 的 LiudaoShared 结构对齐：头 8×u32 + 8 岛 × 48 字节。
    static const char* kLiudaoBridge = R"PY(
import gc as _ldgc
import mmap as _ldmmap
import struct as _ldstruct
import os as _ldos

_LD_ISLANDS = 8
_LD_BYTES = 32 + _LD_ISLANDS * 80
_ld_live = None

def _ldOpen():
    global _ld_live
    if _ld_live is not None:
        return _ld_live
    try:
        _ld_live = _ldmmap.mmap(-1, _LD_BYTES,
                                tagname='OnmyojiLiudaoShared_%d' % _ldos.getpid())
    except Exception:
        _ld_live = False
    return _ld_live

def _ld_scan():
    """扫当前可见的浮动岛（ImageView，nodeLevel==6）→ 写共享内存。"""
    m = _ldOpen()
    if not m:
        return False
    req = 0
    seq = 0
    try:
        m.seek(0)
        magic, ver, req, served, seq, cnt, status, rsv = _ldstruct.unpack('<8I', m.read(32))
        if magic != 0x4C444953:
            return False
        islands = []
        for o in _ldgc.get_objects():
            try:
                if type(o).__name__ != 'ImageView':
                    continue
                nm = ''
                try:
                    nm = o.getName() or ''
                except Exception:
                    pass
                if nm not in ('area_title', 'island_title'):
                    continue
                gid = o.getNodeGID()
                if not isinstance(gid, int):
                    continue
                if o.getNodeLevel() != 6:
                    continue
                if not o.isVisible():
                    continue
                p = o.getPosition()
                x = float(p.x)
                y = float(p.y)
                path = ''
                try:
                    vr = o.getVirtualRenderer()
                    sp = vr.getSprite()
                    tex = sp.getTexture()
                    path = tex.getFullPath() or tex.getTextureFileName() or ''
                except Exception:
                    pass
                islands.append((x, y, gid, path))
            except Exception:
                continue
        seq += 1
        n = len(islands)
        if n > _LD_ISLANDS:
            n = _LD_ISLANDS
        m.seek(0)
        m.write(_ldstruct.pack('<8I', 0x4C444953, 1, req, req, seq, n, 0, 0))
        for i in range(_LD_ISLANDS):
            if i < n:
                x, y, gid, path = islands[i]
                tb = str(path)[:63].encode('utf-8', 'ignore')
                m.write(_ldstruct.pack('<3fI64s', x, y, 0.0, gid & 0xFFFFFFFF, tb))
            else:
                m.write(_ldstruct.pack('<3fI64s', 0.0, 0.0, 0.0, 0, b''))
        return True
    except Exception:
        try:
            m.seek(0)
            m.write(_ldstruct.pack('<8I', 0x4C444953, 1, req, req, seq, 0, 1, 0))
        except Exception:
            pass
        return False

def _ld_tick():
    """DLL 轮询线程调用：requestId != servedId 时扫一次。"""
    m = _ldOpen()
    if not m:
        return
    try:
        m.seek(0)
        magic, ver, req, served, seq, cnt, status, rsv = _ldstruct.unpack('<8I', m.read(32))
    except Exception:
        return
    if magic != 0x4C444953 or req == served:
        return
    _ld_scan()
)PY";

    // ---- 六道之门技能等级扫描（按需，由 _ls_tick 触发）----
    // 与 qtTest 的 LiudaoSkillShared 结构对齐：头 8×u32 + 16 技能 × 8 字节。
    // 扫当前可见技能面板：ImageView name=img_icon，纹理 icon/skill/<id>.png，
    // 同一 pnl_item 下 img_level 的子 Text(txt_des) 文本即等级。
    static const char* kLiudaoSkillBridge = R"PY(
import gc as _lsgc
import mmap as _lsmmap
import struct as _lsstruct
import os as _lsos
import re as _lsre

_LS_SKILLS = 16
_LS_BYTES = 32 + _LS_SKILLS * 8
_ls_live = None
_ls_icon_re = _lsre.compile(r'icon/skill/(\d+)\.png')

def _lsOpen():
    global _ls_live
    if _ls_live is not None:
        return _ls_live
    try:
        _ls_live = _lsmmap.mmap(-1, _LS_BYTES,
                                tagname='OnmyojiLiudaoSkillShared_%d' % _lsos.getpid())
    except Exception:
        _ls_live = False
    return _ls_live

def _ls_eff_visible(o):
    cur = o
    for _ in range(24):
        if cur is None:
            return True
        try:
            if not cur.isVisible():
                return False
        except Exception:
            pass
        try:
            cur = cur.getParent()
        except Exception:
            break
    return True

def _ls_text(o):
    for k in ('getString', 'getText', 'getTitleText'):
        m = getattr(o, k, None)
        if m is None:
            continue
        try:
            v = m()
            if v is not None:
                return str(v)
        except Exception:
            pass
    return ''

def _ls_scan():
    """扫当前可见技能面板（img_icon + img_level 下的 Text）→ 写共享内存。"""
    m = _lsOpen()
    if not m:
        return False
    req = 0
    seq = 0
    try:
        m.seek(0)
        magic, ver, req, served, seq, cnt, status, rsv = _lsstruct.unpack('<8I', m.read(32))
        if magic != 0x4C44534B:
            return False
        found = {}
        for o in _lsgc.get_objects():
            try:
                if type(o).__name__ != 'ImageView':
                    continue
                if o.getName() != 'img_icon':
                    continue
                gid = o.getNodeGID()
                if not isinstance(gid, int):
                    continue
                if not _ls_eff_visible(o):
                    continue
                path = ''
                try:
                    vr = o.getVirtualRenderer()
                    sp = vr.getSprite()
                    tex = sp.getTexture()
                    path = tex.getFullPath() or tex.getTextureFileName() or ''
                except Exception:
                    pass
                mm = _ls_icon_re.search(path or '')
                if not mm:
                    continue
                sid = int(mm.group(1))
                level = -1
                cur = o
                for _ in range(5):
                    try:
                        cur = cur.getParent()
                    except Exception:
                        cur = None
                    if cur is None:
                        break
                    try:
                        if cur.getName() != 'pnl_item':
                            continue
                    except Exception:
                        continue
                    try:
                        ch = cur.getChildren()
                    except Exception:
                        ch = None
                    if ch is None:
                        break
                    for c in list(ch):
                        try:
                            if c.getName() != 'img_level':
                                continue
                        except Exception:
                            continue
                        try:
                            grand = c.getChildren()
                        except Exception:
                            grand = None
                        if grand is None:
                            continue
                        for g in list(grand):
                            t = _ls_text(g).strip()
                            if t.isdigit():
                                level = int(t)
                                break
                        if level >= 0:
                            break
                    break
                if level >= 0:
                    if sid not in found or level > found[sid]:
                        found[sid] = level
            except Exception:
                continue
        items = sorted(found.items())[:_LS_SKILLS]
        seq += 1
        m.seek(0)
        m.write(_lsstruct.pack('<8I', 0x4C44534B, 1, req, req, seq, len(items), 0, 0))
        for i in range(_LS_SKILLS):
            if i < len(items):
                sid, lv = items[i]
                m.write(_lsstruct.pack('<2I', sid & 0xFFFFFFFF, lv & 0xFFFFFFFF))
            else:
                m.write(_lsstruct.pack('<2I', 0, 0))
        return True
    except Exception:
        try:
            m.seek(0)
            m.write(_lsstruct.pack('<8I', 0x4C44534B, 1, req, req, seq, 0, 1, 0))
        except Exception:
            pass
        return False

def _ls_tick():
    """DLL 轮询线程调用：requestId != servedId 时扫一次。"""
    m = _lsOpen()
    if not m:
        return
    try:
        m.seek(0)
        magic, ver, req, served, seq, cnt, status, rsv = _lsstruct.unpack('<8I', m.read(32))
    except Exception:
        return
    if magic != 0x4C44534B or req == served:
        return
    _ls_scan()
)PY";

    const int st = gilEnsure ? gilEnsure() : 0;
    const int rc = run(kBridge);
    if (rc != 0 && errClear) errClear();
    const int rcLd = run(kLiudaoBridge);
    if (rcLd != 0 && errClear) errClear();
    const int rcLs = run(kLiudaoSkillBridge);
    if (rcLs != 0 && errClear) errClear();
    if (gilRelease && st) gilRelease(st);
    Log(L"Python: 名单桥装载 rc=%d，状态文件 %hs", rc, g_gwStatePath.c_str());
}

// 读状态文件并填充共享内存帧；返回名单条数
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

    uint32_t n2 = 0;
    const char* cur = fairCsv;
    while (*cur && n2 < kEntityCapacity) {
        char* end = nullptr;
        const long id = strtol(cur, &end, 10);
        if (end == cur) break;
        cur = (*end == ',') ? end + 1 : end;

        auto& e = frame.entities[n2];
        e.addr = static_cast<uint64_t>(id) | (static_cast<uint64_t>(n2) << 32);
        e.x = static_cast<float>(n2);
        e.y = 0.0f;
        e.vx = 0.0f;
        e.heroId = static_cast<uint32_t>(id);
        e.obs = static_cast<uint32_t>(count);
        memset(e.name, 0, sizeof(e.name));
        ++n2;
    }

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

    static bool s_hadData = false;
    if (n2 > 0 && !s_hadData) {
        s_hadData = true;
        Log(L"百鬼名单: 已锁定场景，%u 只 / 豆子 %d / 候选 %u", n2, bean, oc);
    } else if (n2 == 0 && s_hadData) {
        // 离开押注面板后 GambleScene 被回收属正常（行走阶段本就没有名单），
        // 不再打误导性的「场景数据消失」，只在重新锁定时提示。
        s_hadData = false;
    }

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
    EnsureGwLiveShared();
    EnsureLiudaoShared();
    EnsureLiudaoSkillShared();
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

        // 六道之门浮岛：按需扫描（qtTest 写了 requestId 才跑一次 Python 扫描）
        if (g_liudaoView && g_liudaoView->requestId != g_liudaoView->servedId) {
            HMODULE exeLd = GetModuleHandleW(nullptr);
            auto runLd = reinterpret_cast<int (*)(const char*)>(
                GetProcAddress(exeLd, "PyRun_SimpleString"));
            auto gilLd = reinterpret_cast<int (*)(void)>(
                GetProcAddress(exeLd, "PyGILState_Ensure"));
            auto relLd = reinterpret_cast<void (*)(int)>(
                GetProcAddress(exeLd, "PyGILState_Release"));
            auto errLd = reinterpret_cast<void (*)(void)>(
                GetProcAddress(exeLd, "PyErr_Clear"));
            if (runLd) {
                const int stLd = gilLd ? gilLd() : 0;
                const int rcLd = runLd("_ld_tick()");
                if (rcLd != 0 && errLd) errLd();
                if (relLd && stLd) relLd(stLd);
            }
        }

        // 六道之门技能等级：按需扫描（qtTest 写了 requestId 才跑一次 Python 扫描）
        if (g_liudaoSkillView && g_liudaoSkillView->requestId != g_liudaoSkillView->servedId) {
            HMODULE exeLs = GetModuleHandleW(nullptr);
            auto runLs = reinterpret_cast<int (*)(const char*)>(
                GetProcAddress(exeLs, "PyRun_SimpleString"));
            auto gilLs = reinterpret_cast<int (*)(void)>(
                GetProcAddress(exeLs, "PyGILState_Ensure"));
            auto relLs = reinterpret_cast<void (*)(int)>(
                GetProcAddress(exeLs, "PyGILState_Release"));
            auto errLs = reinterpret_cast<void (*)(void)>(
                GetProcAddress(exeLs, "PyErr_Clear"));
            if (runLs) {
                const int stLs = gilLs ? gilLs() : 0;
                const int rcLs = runLs("_ls_tick()");
                if (rcLs != 0 && errLs) errLs();
                if (relLs && stLs) relLs(stLs);
            }
        }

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

        // 注入 6 秒后摸一次相机/模型的取坐标接口（一次性）
        if (passCount == 6 && pyprobe::g_gwStatePath.empty() == false) {
            HMODULE exe2 = GetModuleHandleW(nullptr);
            auto run2 = reinterpret_cast<int (*)(const char*)>(
                GetProcAddress(exe2, "PyRun_SimpleString"));
            auto ge2 = reinterpret_cast<int (*)(void)>(GetProcAddress(exe2, "PyGILState_Ensure"));
            auto gr2 = reinterpret_cast<void (*)(int)>(GetProcAddress(exe2, "PyGILState_Release"));
            if (run2) {
                const std::string camPath =
                    pyprobe::ModuleFilePath(g_hModule, "pyprobe_out.txt");
                char cmd2[512];
                snprintf(cmd2, sizeof(cmd2), "_gw_cam(r\"%s\")", camPath.c_str());
                const int st2 = ge2 ? ge2() : 0;
                run2(cmd2);
                if (gr2 && st2) gr2(st2);
            }
        }

        // 自动截图已停用：投豆只需要内存数据，截图会白占渲染线程。
        // 采样线程若还写 shot.flag，直接清掉，不做 CaptureFrame。
        {
            static const std::string shotFlag = pyprobe::ModuleFilePath(g_hModule, "shot.flag");
            if (GetFileAttributesA(shotFlag.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileA(shotFlag.c_str());
            }
        }

        // 注入 3 秒后启动连续采样线程（约 5 分钟），覆盖整个行走回合
        if (passCount == 3 && !pyprobe::g_gwStatePath.empty()) {
            if (HANDLE h = CreateThread(nullptr, 0, pyprobe::GwWatchWorker, nullptr, 0, nullptr)) {
                pyprobe::g_gwWatchThread = h;   // 不立即关闭：停止时要等它退出
                Log(L"Python: 连续采样线程已启动（0.2s/帧，最长 300s）");
            }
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

    // 0) 先让连续采样线程退出：_gw_auto 每 0.2s 检查一次 stop_watch.flag，
    //    不先停掉它就在别的线程里卸载 DLL 会直接崩。
    if (pyprobe::g_gwWatchThread) {
        const std::string stop = pyprobe::ModuleFilePath(g_hModule, "stop_watch.flag");
        FILE* fp = fopen(stop.c_str(), "wb");
        if (fp) fclose(fp);
        if (WaitForSingleObject(pyprobe::g_gwWatchThread, 4000) != WAIT_OBJECT_0) {
            Log(L"等待连续采样线程退出超时（继续清理）");
        }
        CloseHandle(pyprobe::g_gwWatchThread);
        pyprobe::g_gwWatchThread = nullptr;
    }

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
                    // 百鬼共享内存与实体扫描无关，必须在这里无条件建好，
                    // 否则不用实体扫描的方案（如百鬼夜行）永远拿不到数据。
                    EnsureGwLiveShared();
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