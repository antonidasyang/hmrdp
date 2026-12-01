// RDP 会话核心：包装 freerdp 客户端实例与事件循环线程
#ifndef HMRDP_RDP_SESSION_H
#define HMRDP_RDP_SESSION_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <freerdp/freerdp.h>
#include <freerdp/client.h>
#include <freerdp/client/disp.h>
#include <freerdp/client/cliprdr.h>
#include <native_window/external_window.h>

namespace hmrdp {

// 与 ArkTS 侧约定的会话状态
enum class SessionState : int32_t {
    Connecting = 0,
    Connected = 1,
    Disconnected = 2,
    Reconnecting = 3, // 网络中断，正在自动重连（message = 第几次尝试）；成功后回 Connected("reconnected")
};

struct SessionConfig {
    std::string host;
    uint16_t port = 3389;
    std::string username;
    std::string password;
    std::string domain;
    uint32_t width = 0;   // 0 = 跟随 surface 尺寸
    uint32_t height = 0;
    uint32_t scale = 100; // DesktopScaleFactor 百分比 [100,500]
    bool dynamicResolution = false; // true: 启用 disp 显示控制，远端分辨率跟随本机窗口
    struct DriveMount {
        std::string name; // 远端盘显示名
        std::string path; // 本地目录绝对路径
    };
    std::vector<DriveMount> drives; // 磁盘重定向：多个本地目录挂成远端网络盘
};

// 状态回调：由 RDP 线程调用，实现方负责线程安全（NAPI 侧用 TSFN）
using StateCallback = void (*)(SessionState state, const char* message, void* userData);

// 证书确认请求：由 RDP 线程调用后阻塞等待 ProvideCertDecision
struct CertInfo {
    const char* host;
    uint16_t port;
    const char* commonName;
    const char* subject;
    const char* issuer;
    const char* fingerprint;
    bool changed;
};
using CertCallback = void (*)(const CertInfo& info, void* userData);

// 远端剪贴板文本 -> ArkTS（RDP 线程调用，实现方负责线程安全）
using ClipCallback = void (*)(const char* utf8Text, void* userData);
// 远端剪贴板图片(PNG) -> ArkTS（RDP 线程调用，实现方负责线程安全）
using ClipImageCallback = void (*)(const uint8_t* data, size_t len, void* userData);

// 远端下发的指针形状。FreeRDP 按 rdpPointer::size 分配后以 rdpPointer* 传回，
// 所以 base 必须是首成员；无构造函数（calloc 出来的），像素缓冲手动管理。
struct HmPointer {
    rdpPointer base;
    uint8_t* bgra;   // width*height，PIXEL_FORMAT_BGRA32，直通 alpha
};

class RdpSession {
public:
    RdpSession(SessionConfig config, StateCallback cb, void* cbUserData);
    void SetCertCallback(CertCallback cb, void* userData);
    void SetClipCallback(ClipCallback cb, void* userData);
    void SetClipImageCallback(ClipImageCallback cb, void* userData);
    // ArkTS：本地剪贴板文本变更时调用（任意线程），触发向远端广告文本格式
    void SetLocalClipboardText(const char* utf8Text);
    // ArkTS：本地剪贴板图片变更时调用（任意线程，PNG 字节），触发向远端广告图片格式
    void SetLocalClipboardImage(const uint8_t* pngData, size_t len);
    ~RdpSession();

    RdpSession(const RdpSession&) = delete;
    RdpSession& operator=(const RdpSession&) = delete;

    // 启动会话线程；失败返回 false（不会触发回调）
    bool Start();
    // 请求断开（异步，线程自行清理后回调 Disconnected）
    void RequestStop();
    // 等待会话线程结束（析构前调用）
    void Join();

    // surface 生命周期（UI/XComponent 线程调用）
    void AttachWindow(OHNativeWindow* window, uint64_t width, uint64_t height);
    void DetachWindow();

    bool IsRunning() const { return running_.load(); }

    // ---- 输入注入（任意线程调用，经队列转发到 RDP 线程）----
    // surface 像素坐标（内部换算为远端桌面坐标）
    void SendPointer(uint16_t flags, float surfaceX, float surfaceY);
    // 直接以远端桌面坐标发送（触控板虚拟指针用）
    void SendPointerDesktop(uint16_t flags, uint16_t desktopX, uint16_t desktopY);
    // delta: 正值向上滚动，单位为标准滚轮档（120/档）
    void SendWheel(int32_t delta, float surfaceX, float surfaceY);
    // 同上，但直接给远端桌面坐标（触控板模式在虚拟指针处滚动）
    void SendWheelDesktop(int32_t delta, uint16_t desktopX, uint16_t desktopY);
    void SendScancode(uint16_t scancode, bool extended, bool down);
    void SendUnicode(uint16_t utf16Unit); // 自动发送按下+抬起

    void GetDesktopSize(uint32_t& w, uint32_t& h) const
    {
        w = desktopWidth_.load();
        h = desktopHeight_.load();
    }

    // ---- 本地绘制的鼠标指针 ----
    // 触控板模式手指不在指针处，远端又不把光标画进画面（RDP 光标走单独的 pointer
    // 更新），不在本地合成就不知道指针在哪。开启后 PresentFrame 把当前形状叠在帧上。
    void SetCursorOverlay(bool on); // 任意线程
    // 是否要远端推送画面（任意线程）：切到后台时关掉省流量，回前台时打开并让远端整屏重绘。
    // 回前台这一下同时是一次写操作——连接在后台已经死掉的话能立刻暴露出来、触发自动重连
    void SetDisplayUpdates(bool allow);
    // 指针当前所在的远端桌面坐标（本地输入与远端 SetPosition 共同维护）
    void GetCursorPos(uint32_t& x, uint32_t& y) const
    {
        x = cursorX_.load();
        y = cursorY_.load();
    }
    // 以下供 freerdp 指针回调使用（RDP 线程）
    void OnPointerSet(const HmPointer* pointer); // 远端切换光标形状
    void OnPointerSetNull();                     // 远端隐藏光标
    void OnPointerSetDefault();                  // 远端要求系统默认箭头
    void OnPointerPosition(uint32_t x, uint32_t y); // 远端移动了光标（如 Win+D 后归位）
    void OnPointerFree(const HmPointer* pointer);   // 指针缓存淘汰，别再引用

    bool IsDynamicResolution() const { return config_.dynamicResolution; }
    // 动态分辨率：请求把远端桌面调整为 w×h（任意线程；经 disp 通道在 RDP 线程下发）
    void RequestResize(uint32_t w, uint32_t h);
    // disp 显示控制通道就绪/断开（RDP 线程，通道连接事件）
    void OnDispConnected(DispClientContext* disp);

    // ---- 以下供 freerdp C 回调使用。注意线程：GFX 开启时 drdynvc 默认异步，
    // EndPaint（MarkDirty）与 DesktopResize（ResizeGdi）在 drdynvc 线程触发，
    // 并非 RDP 主线程 ----
    void MarkDirty(int32_t x, int32_t y, int32_t w, int32_t h); // EndPaint 标记有新帧
    void PresentIfDirty();                                       // 每轮事件后合并提交一次
    void OnDesktopResize(uint32_t w, uint32_t h);
    // DesktopResize 回调：gdi_resize（释放重建 primary_buffer）与 PresentFrame 的
    // 整帧拷贝互斥，否则动态分辨率切换时读已释放内存闪退
    bool ResizeGdi(uint32_t w, uint32_t h);
    void NotifyState(SessionState state, const char* message);
    bool StopRequested() const; // 用户是否已请求断开（任意线程）
    // RDP 线程调用：通知 UI 并阻塞等待决策（0 拒绝 / 1 永久接受 / 2 本次接受）
    uint32_t RequestCertDecision(const CertInfo& info);
    // 任意线程调用：投递用户决策
    void ProvideCertDecision(int32_t decision);
    // cliprdr 剪贴板通道就绪/断开（RDP 线程，通道连接事件）
    void OnCliprdrConnected(CliprdrClientContext* cliprdr);
    void OnCliprdrDisconnected();
    // 以下供 cliprdr 静态回调使用（均在 RDP 线程）
    void SendClipboardFormatList();                       // 向远端广告本地格式
    bool CopyLocalClipboardUtf8(std::string& out);        // 取本地剪贴板文本（UTF-8）
    bool CopyLocalClipboardImage(std::vector<uint8_t>& out); // 取本地剪贴板图片(PNG)
    void DeliverRemoteClipboard(const std::string& utf8); // 远端文本 -> ArkTS
    void DeliverRemoteClipboardImage(const uint8_t* data, size_t len); // 远端图片 -> ArkTS
    CliprdrClientContext* Cliprdr() const { return cliprdr_; }
    const SessionConfig& Config() const { return config_; }
    freerdp* Instance() const { return instance_; }

private:
    struct InputEvent {
        enum class Kind : uint8_t { Mouse, Scancode, Unicode };
        Kind kind;
        uint16_t flags;
        uint16_t x;
        uint16_t y;
        uint16_t code;
        bool extended;
        bool down;
    };

    void ThreadMain();
    bool ApplySettings();
    bool PresentFrame(); // 全帧拷贝到 NativeWindow（含行 stride 处理）
    void PushInput(const InputEvent& event);
    void DrainInput();
    bool MapToDesktop(float sx, float sy, uint16_t& dx, uint16_t& dy);
    void ApplyOutputIfPending();        // RDP 线程：把 SetDisplayUpdates 的请求发给远端
    bool RunEventLoop();                // RDP 线程：事件循环；返回 true = 用户主动停止
    bool TryAutoReconnect();            // RDP 线程：网络中断后自动重连，成功返回 true
    void SendResizeIfPending();         // RDP 线程：有待定尺寸则经 disp 下发布局
    void AdvertiseClipboardIfPending(); // RDP 线程：本地剪贴板有更新则广告格式
    // 把当前指针形状 alpha 混合到已拷贝好的输出缓冲上（PresentFrame 内、windowMutex_ 已持有）
    void DrawCursor(uint8_t* dst, uint32_t dstStride, int32_t frameW, int32_t frameH);
    void EnsureDefaultCursor(); // 懒生成内置箭头（按 DesktopScaleFactor 整数放大）
    void RequestPresent();      // 光标变化时也要重新提交一帧

    SessionConfig config_;
    StateCallback stateCb_;
    void* stateCbUserData_;

    rdpContext* context_ = nullptr;
    freerdp* instance_ = nullptr;
    HANDLE stopEvent_ = nullptr;

    std::thread thread_;
    std::atomic<bool> running_{ false };
    std::atomic<bool> outputPending_{ false };
    std::atomic<bool> outputAllow_{ true };

    std::mutex windowMutex_;
    OHNativeWindow* window_ = nullptr;
    uint64_t surfaceWidth_ = 0;
    uint64_t surfaceHeight_ = 0;
    bool geometryDirty_ = true;

    std::atomic<uint32_t> desktopWidth_{ 0 };
    std::atomic<uint32_t> desktopHeight_{ 0 };

    // disp 动态分辨率（disp_ 仅 RDP 线程访问）
    DispClientContext* disp_ = nullptr;
    std::atomic<uint32_t> pendingW_{ 0 };
    std::atomic<uint32_t> pendingH_{ 0 };
    std::atomic<bool> resizePending_{ false };
    std::atomic<uint64_t> resizeRequestMs_{ 0 }; // 最近一次请求时刻，尺寸稳定后才下发
    uint32_t layoutScale_ = 100;

    // cliprdr 剪贴板（cliprdr_ 仅 RDP 线程访问）
    CliprdrClientContext* cliprdr_ = nullptr;
    std::mutex clipMutex_;
    std::string localClipUtf8_;
    bool haveLocalClip_ = false;
    std::vector<uint8_t> localClipImagePng_; // 本地剪贴板图片(PNG)
    bool haveLocalClipImage_ = false;
    std::atomic<bool> advertisePending_{ false };
    ClipCallback clipCb_ = nullptr;
    void* clipCbUserData_ = nullptr;
    ClipImageCallback clipImageCb_ = nullptr;
    void* clipImageCbUserData_ = nullptr;

    // 帧提交。presentPending_ 由 drdynvc 线程（GFX EndPaint）置位、RDP 线程消费；
    // 计数仅 RDP 线程访问
    std::atomic<bool> presentPending_{ false };
    uint32_t presentCount_ = 0;  // 提交频率诊断计数
    uint64_t presentLogMs_ = 0;

    // 本地指针。pointer_ 由 RDP 线程的指针回调写、PresentFrame（RDP 线程）读；
    // 位置由触摸线程写，故用原子。cursorMutex_ 兜住形状指针与默认箭头缓冲。
    std::mutex cursorMutex_;
    const HmPointer* pointer_ = nullptr; // 当前形状；nullptr 时看 pointerHidden_ 决定画默认箭头还是不画
    bool pointerHidden_ = false;
    std::vector<uint8_t> defaultCursor_; // 内置箭头 BGRA32
    uint32_t defaultCursorW_ = 0;
    uint32_t defaultCursorH_ = 0;
    std::atomic<bool> cursorOverlay_{ false };
    std::atomic<bool> cursorInit_{ false }; // 首次拿到桌面尺寸时把指针放到屏幕中央
    std::atomic<uint32_t> cursorX_{ 0 };
    std::atomic<uint32_t> cursorY_{ 0 };

    std::mutex inputMutex_;
    std::deque<InputEvent> inputQueue_;
    HANDLE inputSignal_ = nullptr;

    CertCallback certCb_ = nullptr;
    void* certCbUserData_ = nullptr;
    HANDLE certEvent_ = nullptr;
    std::atomic<int32_t> certDecision_{ 0 };
};

} // namespace hmrdp

#endif // HMRDP_RDP_SESSION_H
