#include "rdp_session.h"

#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <strings.h>

#include <cstring>

#include <freerdp/gdi/gdi.h>
#include <freerdp/graphics.h>
#include <freerdp/codec/color.h>
#include <freerdp/input.h>
#include <freerdp/settings.h>
#include <freerdp/error.h>
#include <freerdp/event.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/client.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/channels/disp.h>
#include <freerdp/channels/cliprdr.h>
#include <winpr/synch.h>
#include <winpr/wlog.h>
#include <winpr/string.h>
#include <winpr/user.h>
#include <winpr/wtsapi.h>
#include <native_buffer/native_buffer.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <vector>

#include "hm_log.h"

namespace hmrdp {

namespace {

// 自动重连：最多尝试次数 × 每次失败后的等待 ≈ 1 分钟
constexpr UINT32 kReconnectMaxRetries = 20;
constexpr SSIZE_T kReconnectDelayMs = 3000;

// 单调时钟毫秒（resize 去抖 / present 频率诊断用，不受系统时间调整影响）
uint64_t NowMs()
{
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
}

// freerdp 上下文扩展：内嵌 rdpClientContext 以复用 FreeRDP 客户端通道 helper
struct HmContext {
    rdpClientContext client;
    RdpSession* session;
};

RdpSession* SessionOf(rdpContext* context)
{
    return reinterpret_cast<HmContext*>(context)->session;
}

BOOL HmBeginPaint(rdpContext* context)
{
    HGDI_WND hwnd = context->gdi->primary->hdc->hwnd;
    hwnd->invalid->null = TRUE;
    hwnd->ninvalid = 0;
    return TRUE;
}

BOOL HmEndPaint(rdpContext* context)
{
    HGDI_WND hwnd = context->gdi->primary->hdc->hwnd;
    if (hwnd->invalid->null)
        return TRUE;
    const HGDI_RGN rgn = hwnd->invalid;
    // 累积脏区包围盒，不在此立即提交；由事件循环每轮合并 present 一次
    SessionOf(context)->MarkDirty(rgn->x, rgn->y, rgn->w, rgn->h);
    return TRUE;
}

BOOL HmDesktopResize(rdpContext* context)
{
    rdpSettings* settings = context->settings;
    const UINT32 w = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
    const UINT32 h = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
    HMLOGI("远端桌面尺寸变更 -> %{public}ux%{public}u", w, h);
    // 注意：GFX 开启时本回调经 gdi_ResetGraphics 在 drdynvc 线程触发（drdynvc 默认
    // async），并非 RDP 主线程；gdi_resize 必须与 PresentFrame 互斥，见 ResizeGdi。
    return SessionOf(context)->ResizeGdi(w, h) ? TRUE : FALSE;
}

// ---- 剪贴板：UTF-8 <-> CF_UNICODETEXT(UTF-16LE) + PNG 图片 ----

// 本地广告 PNG 时用的注册格式 id（哨兵；远端按 formatName="PNG" 识别回此 id 请求）
constexpr UINT32 kClipPngFormatId = 0xC000u;
// PNG 签名，用于识别远端 FormatDataResponse 是否为图片（文本是 UTF-16，不会撞）
constexpr uint8_t kPngSig[] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };

std::vector<uint8_t> Utf8ToCfUnicode(const std::string& utf8)
{
    std::vector<uint8_t> out;
    if (utf8.empty())
        return out;
    size_t sz = 0;
    WCHAR* w = ConvertUtf8ToWCharAlloc(utf8.c_str(), &sz);
    if (!w)
        return out;
    size_t units = 0;
    while (w[units] != 0)
        units++;
    const size_t bytes = (units + 1) * sizeof(WCHAR); // 含结尾 NUL
    out.resize(bytes);
    memcpy(out.data(), w, bytes);
    free(w);
    return out;
}

std::string CfUnicodeToUtf8(const BYTE* data, size_t size)
{
    if (!data || size < sizeof(WCHAR))
        return std::string();
    const WCHAR* w = reinterpret_cast<const WCHAR*>(data);
    size_t units = size / sizeof(WCHAR);
    while (units > 0 && w[units - 1] == 0) // 去尾部 NUL
        units--;
    if (units == 0)
        return std::string();
    size_t outLen = 0;
    char* u8 = ConvertWCharNToUtf8Alloc(w, units, &outLen);
    std::string s = u8 ? std::string(u8, outLen) : std::string();
    if (u8)
        free(u8);
    return s;
}

// ---- cliprdr 静态回调（均在 RDP 线程；session 经 context->custom 获取）----

UINT HmCliprdrMonitorReady(CliprdrClientContext* context, const CLIPRDR_MONITOR_READY* /*ready*/)
{
    CLIPRDR_GENERAL_CAPABILITY_SET general = {};
    general.capabilitySetType = CB_CAPSTYPE_GENERAL;
    general.capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN;
    general.version = CB_CAPS_VERSION_2;
    general.generalFlags = CB_USE_LONG_FORMAT_NAMES;
    CLIPRDR_CAPABILITIES caps = {};
    caps.cCapabilitiesSets = 1;
    caps.capabilitySets = reinterpret_cast<CLIPRDR_CAPABILITY_SET*>(&general);
    context->ClientCapabilities(context, &caps);
    reinterpret_cast<RdpSession*>(context->custom)->SendClipboardFormatList();
    return CHANNEL_RC_OK;
}

UINT HmCliprdrServerCapabilities(CliprdrClientContext* /*context*/,
                                 const CLIPRDR_CAPABILITIES* /*caps*/)
{
    return CHANNEL_RC_OK;
}

UINT HmCliprdrServerFormatList(CliprdrClientContext* context, const CLIPRDR_FORMAT_LIST* list)
{
    CLIPRDR_FORMAT_LIST_RESPONSE resp = {};
    resp.common.msgFlags = CB_RESPONSE_OK;
    context->ClientFormatListResponse(context, &resp);
    // 优先文本；无文本再看图片（PNG 优先；CF_DIB 兜底首版未实现转换，暂不请求）。
    // 每次只请求一种格式，响应用 PNG 签名探测分发，无需状态跟踪。
    bool hasText = false;
    UINT32 pngId = 0;
    bool hasPng = false;
    for (UINT32 i = 0; i < list->numFormats; i++) {
        const UINT32 id = list->formats[i].formatId;
        if (id == CF_UNICODETEXT || id == CF_TEXT || id == CF_OEMTEXT) {
            hasText = true;
        } else if (list->formats[i].formatName &&
                   strcasecmp(list->formats[i].formatName, "PNG") == 0) {
            pngId = id;
            hasPng = true;
        }
    }
    if (hasText) {
        CLIPRDR_FORMAT_DATA_REQUEST req = {};
        req.requestedFormatId = CF_UNICODETEXT;
        context->ClientFormatDataRequest(context, &req);
    } else if (hasPng) {
        CLIPRDR_FORMAT_DATA_REQUEST req = {};
        req.requestedFormatId = pngId;
        context->ClientFormatDataRequest(context, &req);
    }
    return CHANNEL_RC_OK;
}

UINT HmCliprdrServerFormatDataRequest(CliprdrClientContext* context,
                                      const CLIPRDR_FORMAT_DATA_REQUEST* req)
{
    RdpSession* session = reinterpret_cast<RdpSession*>(context->custom);
    std::vector<uint8_t> bytes;
    HMLOGI("剪贴板: 远端请求数据 formatId=%{public}u", req->requestedFormatId);
    if (req->requestedFormatId == CF_UNICODETEXT) {
        std::string u8;
        if (session->CopyLocalClipboardUtf8(u8))
            bytes = Utf8ToCfUnicode(u8);
    } else if (req->requestedFormatId == kClipPngFormatId) {
        // 远端请求我们广告的 PNG 图片
        session->CopyLocalClipboardImage(bytes);
    }
    HMLOGI("剪贴板: 远端请求响应 %{public}zu 字节", bytes.size());
    CLIPRDR_FORMAT_DATA_RESPONSE resp = {};
    if (!bytes.empty()) {
        resp.common.msgFlags = CB_RESPONSE_OK;
        resp.common.dataLen = static_cast<UINT32>(bytes.size());
        resp.requestedFormatData = bytes.data();
    } else {
        resp.common.msgFlags = CB_RESPONSE_FAIL;
    }
    return context->ClientFormatDataResponse(context, &resp);
}

UINT HmCliprdrServerFormatDataResponse(CliprdrClientContext* context,
                                       const CLIPRDR_FORMAT_DATA_RESPONSE* resp)
{
    RdpSession* session = reinterpret_cast<RdpSession*>(context->custom);
    if (!(resp->common.msgFlags & CB_RESPONSE_OK) || !resp->requestedFormatData ||
        resp->common.dataLen == 0)
        return CHANNEL_RC_OK;
    const BYTE* data = resp->requestedFormatData;
    const UINT32 len = resp->common.dataLen;
    // PNG 图片响应（数据以 PNG 签名开头）；否则按文本（CF_UNICODETEXT UTF-16LE）
    if (len >= sizeof(kPngSig) && memcmp(data, kPngSig, sizeof(kPngSig)) == 0) {
        HMLOGI("剪贴板: 远端图片响应 %{public}u 字节 PNG", len);
        session->DeliverRemoteClipboardImage(data, len);
    } else if (len >= sizeof(WCHAR)) {
        HMLOGI("剪贴板: 远端文本响应 %{public}u 字节", len);
        const std::string u8 = CfUnicodeToUtf8(data, len);
        if (!u8.empty())
            session->DeliverRemoteClipboard(u8);
    }
    return CHANNEL_RC_OK;
}

// 额外订阅（与 FreeRDP 通用处理并存）：捕获 disp / cliprdr 通道上下文
void HmOnChannelConnected(void* context, const ChannelConnectedEventArgs* e)
{
    RdpSession* session = SessionOf(reinterpret_cast<rdpContext*>(context));
    if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0)
        session->OnDispConnected(reinterpret_cast<DispClientContext*>(e->pInterface));
    else if (strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0)
        session->OnCliprdrConnected(reinterpret_cast<CliprdrClientContext*>(e->pInterface));
}

void HmOnChannelDisconnected(void* context, const ChannelDisconnectedEventArgs* e)
{
    RdpSession* session = SessionOf(reinterpret_cast<rdpContext*>(context));
    if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0)
        session->OnDispConnected(nullptr);
    else if (strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0)
        session->OnCliprdrDisconnected();
}

// ---- 指针形状回调：远端光标不在画面里，形状/位置单独下发，本地按需合成 ----

BOOL HmPointerNew(rdpContext* context, rdpPointer* pointer)
{
    HmPointer* p = reinterpret_cast<HmPointer*>(pointer);
    if (!p || pointer->width == 0 || pointer->height == 0)
        return FALSE;
    const size_t size = 4ull * pointer->width * pointer->height;
    p->bgra = static_cast<uint8_t*>(malloc(size));
    if (!p->bgra)
        return FALSE;
    // xor/and 掩码 -> 直通 alpha 的 BGRA；单色“反色”光标由 FreeRDP 近似处理
    if (!freerdp_image_copy_from_pointer_data(p->bgra, PIXEL_FORMAT_BGRA32, 0, 0, 0, pointer->width,
                                              pointer->height, pointer->xorMaskData,
                                              pointer->lengthXorMask, pointer->andMaskData,
                                              pointer->lengthAndMask, pointer->xorBpp,
                                              &context->gdi->palette)) {
        free(p->bgra);
        p->bgra = nullptr;
        return FALSE;
    }
    return TRUE;
}

void HmPointerFree(rdpContext* context, rdpPointer* pointer)
{
    HmPointer* p = reinterpret_cast<HmPointer*>(pointer);
    if (!p)
        return;
    SessionOf(context)->OnPointerFree(p);
    free(p->bgra);
    p->bgra = nullptr;
}

BOOL HmPointerSet(rdpContext* context, rdpPointer* pointer)
{
    SessionOf(context)->OnPointerSet(reinterpret_cast<const HmPointer*>(pointer));
    return TRUE;
}

BOOL HmPointerSetNull(rdpContext* context)
{
    SessionOf(context)->OnPointerSetNull();
    return TRUE;
}

BOOL HmPointerSetDefault(rdpContext* context)
{
    SessionOf(context)->OnPointerSetDefault();
    return TRUE;
}

BOOL HmPointerSetPosition(rdpContext* context, UINT32 x, UINT32 y)
{
    SessionOf(context)->OnPointerPosition(x, y);
    return TRUE;
}

void HmRegisterPointer(rdpGraphics* graphics)
{
    rdpPointer pointer = {};
    pointer.size = sizeof(HmPointer);
    pointer.New = HmPointerNew;
    pointer.Free = HmPointerFree;
    pointer.Set = HmPointerSet;
    pointer.SetNull = HmPointerSetNull;
    pointer.SetDefault = HmPointerSetDefault;
    pointer.SetPosition = HmPointerSetPosition;
    graphics_register_pointer(graphics, &pointer);
}

// 内置默认箭头（经典 Windows 箭头 12×19，热点 (0,0)）：X=黑边 o=白填充 .=透明。
// 远端要求 SYSPTR_DEFAULT、或形状尚未下发时用它。
constexpr uint32_t kArrowW = 12;
constexpr uint32_t kArrowH = 19;
const char* const kArrowRows[kArrowH] = {
    "X...........",
    "XX..........",
    "XoX.........",
    "XooX........",
    "XoooX.......",
    "XooooX......",
    "XoooooX.....",
    "XooooooX....",
    "XoooooooX...",
    "XooooooooX..",
    "XoooooooooX.",
    "XooooooXXXXX",
    "XoooXooX....",
    "XooXXooX....",
    "XoX..XooX...",
    "XX...XooX...",
    "X.....XooX..",
    "......XooX..",
    ".......XX...",
};

BOOL HmPreConnect(freerdp* instance)
{
    rdpContext* context = instance->context;
    // 订阅通道连接事件：GFX 通道就绪时 FreeRDP helper 自动挂接 gdi 图形管线
    PubSub_SubscribeChannelConnected(context->pubSub,
                                     freerdp_client_OnChannelConnectedEventHandler);
    PubSub_SubscribeChannelDisconnected(context->pubSub,
                                        freerdp_client_OnChannelDisconnectedEventHandler);
    // 我方处理器：捕获 disp（显示控制）上下文，用于动态分辨率
    PubSub_SubscribeChannelConnected(context->pubSub, HmOnChannelConnected);
    PubSub_SubscribeChannelDisconnected(context->pubSub, HmOnChannelDisconnected);

    if (!freerdp_client_load_addins(context->channels, context->settings))
        return FALSE;
    return TRUE;
}

BOOL HmPostConnect(freerdp* instance)
{
    if (!gdi_init(instance, PIXEL_FORMAT_RGBX32))
        return FALSE;
    HmRegisterPointer(instance->context->graphics); // gdi 只注册 bitmap/glyph，指针要自己挂

    rdpUpdate* update = instance->context->update;
    update->BeginPaint = HmBeginPaint;
    update->EndPaint = HmEndPaint;
    update->DesktopResize = HmDesktopResize;

    RdpSession* session = SessionOf(instance->context);
    HMLOGI("已连接，远端桌面 %{public}dx%{public}d 缩放 %{public}u%%", instance->context->gdi->width,
           instance->context->gdi->height,
           freerdp_settings_get_uint32(instance->context->settings, FreeRDP_DesktopScaleFactor));
    session->OnDesktopResize(instance->context->gdi->width, instance->context->gdi->height);
    session->NotifyState(SessionState::Connected, "");
    return TRUE;
}

void HmPostDisconnect(freerdp* instance)
{
    gdi_free(instance);
}

DWORD HmVerifyCertificateEx(freerdp* instance, const char* host, UINT16 port,
                            const char* common_name, const char* subject, const char* issuer,
                            const char* fingerprint, DWORD /*flags*/)
{
    CertInfo info = { host, port, common_name, subject, issuer, fingerprint, false };
    return SessionOf(instance->context)->RequestCertDecision(info);
}

DWORD HmVerifyChangedCertificateEx(freerdp* instance, const char* host, UINT16 port,
                                   const char* common_name, const char* subject,
                                   const char* issuer, const char* new_fingerprint,
                                   const char* /*old_subject*/, const char* /*old_issuer*/,
                                   const char* /*old_fingerprint*/, DWORD /*flags*/)
{
    CertInfo info = { host, port, common_name, subject, issuer, new_fingerprint, true };
    return SessionOf(instance->context)->RequestCertDecision(info);
}

// 自动重连每次失败后的等待；返回 -1 = 放弃（用户已断开）
SSIZE_T HmRetryDialog(freerdp* instance, const char* what, size_t current, void* /*userarg*/)
{
    RdpSession* session = SessionOf(instance->context);
    if (session->StopRequested())
        return -1;
    HMLOGW("自动重连 %{public}s 第 %{public}zu 次", what ? what : "", current + 1);
    const std::string n = std::to_string(current + 1);
    session->NotifyState(SessionState::Reconnecting, n.c_str());
    return kReconnectDelayMs;
}

// 自动重连两次尝试之间每 10ms 调一次：用户点了断开就立刻中止
BOOL HmReconnectWindowEvents(freerdp* instance)
{
    return SessionOf(instance->context)->StopRequested() ? FALSE : TRUE;
}

BOOL HmClientNew(freerdp* instance, rdpContext* context)
{
    instance->PreConnect = HmPreConnect;
    instance->PostConnect = HmPostConnect;
    instance->PostDisconnect = HmPostDisconnect;
    instance->VerifyCertificateEx = HmVerifyCertificateEx;
    instance->VerifyChangedCertificateEx = HmVerifyChangedCertificateEx;
    (void)context;
    return TRUE;
}

void HmClientFree(freerdp* /*instance*/, rdpContext* /*context*/) {}

// 把 winpr 日志汇入 hilog，便于真机排障
BOOL WlogToHilog(const wLogMessage* msg)
{
    if (!msg || !msg->TextString)
        return TRUE;
    LogLevel level = msg->Level >= WLOG_ERROR ? LOG_ERROR
                     : msg->Level >= WLOG_WARN ? LOG_WARN
                                               : LOG_INFO;
    OH_LOG_Print(LOG_APP, level, HM_DOMAIN, "FreeRDP", "%{public}s", msg->TextString);
    return TRUE;
}

void SetupWlog()
{
    wLog* root = WLog_GetRoot();
    WLog_SetLogAppenderType(root, WLOG_APPENDER_CALLBACK);
    wLogAppender* appender = WLog_GetLogAppender(root);
    if (!appender)
        return;
    static wLogCallbacks callbacks = {};
    callbacks.message = WlogToHilog;
    WLog_ConfigureAppender(appender, "callbacks", reinterpret_cast<void*>(&callbacks));
    WLog_SetLogLevel(root, WLOG_INFO);
}

} // namespace

RdpSession::RdpSession(SessionConfig config, StateCallback cb, void* cbUserData)
    : config_(std::move(config)), stateCb_(cb), stateCbUserData_(cbUserData)
{
}

RdpSession::~RdpSession()
{
    RequestStop();
    Join();
    if (context_) {
        freerdp_client_context_free(context_);
        context_ = nullptr;
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (inputSignal_) {
        CloseHandle(inputSignal_);
        inputSignal_ = nullptr;
    }
    if (certEvent_) {
        CloseHandle(certEvent_);
        certEvent_ = nullptr;
    }
}

void RdpSession::SetCertCallback(CertCallback cb, void* userData)
{
    certCb_ = cb;
    certCbUserData_ = userData;
}

uint32_t RdpSession::RequestCertDecision(const CertInfo& info)
{
    if (!certCb_ || !certEvent_) {
        HMLOGW("无证书确认回调，默认本次接受: %{public}s:%{public}u", info.host, info.port);
        return 2;
    }
    certDecision_.store(-1);
    certCb_(info, certCbUserData_);

    // 等待用户决策；stopEvent 触发或超时(120s)按拒绝处理
    HANDLE handles[2] = { certEvent_, stopEvent_ };
    const DWORD status = WaitForMultipleObjects(2, handles, FALSE, 120000);
    if (status != WAIT_OBJECT_0)
        return 0;
    const int32_t decision = certDecision_.load();
    return decision < 0 ? 0 : static_cast<uint32_t>(decision);
}

void RdpSession::ProvideCertDecision(int32_t decision)
{
    certDecision_.store(decision);
    if (certEvent_)
        SetEvent(certEvent_);
}

bool RdpSession::ApplySettings()
{
    rdpSettings* settings = context_->settings;
    bool ok = true;
    ok = ok && freerdp_settings_set_string(settings, FreeRDP_ServerHostname, config_.host.c_str());
    ok = ok && freerdp_settings_set_uint32(settings, FreeRDP_ServerPort, config_.port);
    ok = ok && freerdp_settings_set_string(settings, FreeRDP_Username, config_.username.c_str());
    ok = ok && freerdp_settings_set_string(settings, FreeRDP_Password, config_.password.c_str());
    if (!config_.domain.empty())
        ok = ok && freerdp_settings_set_string(settings, FreeRDP_Domain, config_.domain.c_str());

    uint32_t w = config_.width;
    uint32_t h = config_.height;
    if (w == 0 || h == 0) {
        std::lock_guard<std::mutex> lock(windowMutex_);
        w = static_cast<uint32_t>(surfaceWidth_);
        h = static_cast<uint32_t>(surfaceHeight_);
    }
    if (w == 0 || h == 0) {
        w = 1280;
        h = 720;
    }
    w &= ~1u; // 偶数对齐（H.264/编解码器友好）
    h &= ~1u;
    ok = ok && freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, w);
    ok = ok && freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, h);
    ok = ok && freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32);

    // HiDPI：让 Windows 按比例放大 UI
    uint32_t scale = config_.scale;
    if (scale < 100)
        scale = 100;
    if (scale > 500)
        scale = 500;
    layoutScale_ = scale; // disp 布局沿用同一 DesktopScaleFactor
    ok = ok && freerdp_settings_set_uint32(settings, FreeRDP_DesktopScaleFactor, scale);
    ok = ok && freerdp_settings_set_uint32(settings, FreeRDP_DeviceScaleFactor, 100);

    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_SoftwareGdi, TRUE);

    // RDP8+ 图形管线 + H.264（AVC420 硬解，见 h264_ohos 子系统）
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, TRUE);
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_GfxH264, TRUE);
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, FALSE);
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, FALSE);
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_GfxProgressive, TRUE); // 无 H.264 时的软件回退
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_GfxSmallCache, FALSE);
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_GfxThinClient, FALSE);
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_SupportDynamicChannels, TRUE);

    // 动态分辨率（RDPEDISP 显示控制）：远端桌面跟随本机窗口，由 SendMonitorLayout 手动下发
    if (config_.dynamicResolution)
        ok = ok && freerdp_settings_set_bool(settings, FreeRDP_SupportDisplayControl, TRUE);

    // 共享剪贴板：注册 cliprdr 静态通道（协议侧由 FreeRDP 处理，本地整合见回调）
    {
        const char* clip_argv[] = { "cliprdr" };
        if (!freerdp_client_add_static_channel(settings, 1, clip_argv))
            HMLOGW("注册 cliprdr 通道失败");
    }

    // 磁盘重定向：把本地目录挂成远端网络盘（rdpdr + drive addin 负责文件 I/O）
    for (const SessionConfig::DriveMount& d : config_.drives) {
        if (d.path.empty())
            continue;
        const char* name = d.name.empty() ? "HMRDP" : d.name.c_str();
        const char* drive_argv[] = { "drive", name, d.path.c_str() };
        if (!freerdp_client_add_device_channel(settings, 3, drive_argv))
            HMLOGW("注册磁盘重定向失败: %{public}s", d.path.c_str());
    }

    // 经典编解码回退（GFX 未协商时）
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_RemoteFxCodec, TRUE);
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_NSCodec, TRUE);
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_FastPathOutput, TRUE);
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_FastPathInput, TRUE);

    // 网络级自动重连（RDP auto-reconnect cookie）。手机切后台会被冻结、网络会切换，
    // 断线很常见：多试几次（约 1 分钟），远端会话还在就能原样接回去
    ok = ok && freerdp_settings_set_bool(settings, FreeRDP_AutoReconnectionEnabled, TRUE);
    ok = ok && freerdp_settings_set_uint32(settings, FreeRDP_AutoReconnectMaxRetries, kReconnectMaxRetries);

    return ok;
}

bool RdpSession::Start()
{
    SetupWlog();

    RDP_CLIENT_ENTRY_POINTS ep = {};
    ep.Version = RDP_CLIENT_INTERFACE_VERSION;
    ep.Size = sizeof(ep);
    ep.ContextSize = sizeof(HmContext);
    ep.ClientNew = HmClientNew;
    ep.ClientFree = HmClientFree;

    context_ = freerdp_client_context_new(&ep);
    if (!context_) {
        HMLOGE("freerdp_client_context_new 失败");
        return false;
    }
    reinterpret_cast<HmContext*>(context_)->session = this;
    instance_ = context_->instance;
    instance_->RetryDialog = HmRetryDialog; // 覆盖 client common 的默认实现（它只打日志、固定 5s）

    if (!ApplySettings()) {
        HMLOGE("应用连接设置失败");
        freerdp_client_context_free(context_);
        context_ = nullptr;
        return false;
    }

    stopEvent_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    inputSignal_ = CreateEventA(nullptr, FALSE, FALSE, nullptr); // 自动复位
    certEvent_ = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!stopEvent_ || !inputSignal_ || !certEvent_)
        return false;

    running_.store(true);
    thread_ = std::thread([this]() { ThreadMain(); });
    return true;
}

void RdpSession::RequestStop()
{
    if (stopEvent_)
        SetEvent(stopEvent_);
}

void RdpSession::Join()
{
    if (thread_.joinable())
        thread_.join();
}

void RdpSession::ThreadMain()
{
    NotifyState(SessionState::Connecting, "");

    if (!freerdp_connect(instance_)) {
        const UINT32 err = freerdp_get_last_error(context_);
        const char* text = freerdp_get_last_error_string(err);
        HMLOGE("连接失败: 0x%{public}x %{public}s", err, text ? text : "");
        NotifyState(SessionState::Disconnected, text ? text : "connect failed");
        running_.store(false);
        return;
    }

    for (;;) {
        if (RunEventLoop())
            break; // 用户主动断开
        if (!TryAutoReconnect())
            break;
    }

    const UINT32 err = freerdp_get_last_error(context_);
    freerdp_disconnect(instance_);
    running_.store(false);

    const char* text = (err != FREERDP_ERROR_SUCCESS) ? freerdp_get_last_error_string(err) : "";
    NotifyState(SessionState::Disconnected, text ? text : "");
}

bool RdpSession::StopRequested() const
{
    return stopEvent_ && WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0;
}

bool RdpSession::TryAutoReconnect()
{
    if (StopRequested())
        return false;
    HMLOGW("连接中断 lastError=0x%{public}x errorInfo=0x%{public}x，尝试自动重连",
           freerdp_get_last_error(context_), freerdp_error_info(instance_));
    NotifyState(SessionState::Reconnecting, "1");
    // 只在网络类断开时重连（远端注销、被别人挤下线、密码错等直接返回 FALSE）
    if (!client_auto_reconnect_ex(instance_, HmReconnectWindowEvents)) {
        HMLOGW("自动重连失败或不适用");
        return false;
    }
    HMLOGI("自动重连成功");
    // 重连不会再走 PostConnect，gdi 与回调都还在；状态要自己通知。
    // 后台期间重连上的话，按当前前后台状态重新告诉远端要不要推画面
    outputPending_.store(true);
    NotifyState(SessionState::Connected, "reconnected");
    return true;
}

void RdpSession::SetDisplayUpdates(bool allow)
{
    outputAllow_.store(allow);
    outputPending_.store(true);
    if (inputSignal_)
        SetEvent(inputSignal_);
}

void RdpSession::ApplyOutputIfPending()
{
    if (!outputPending_.exchange(false) || !context_ || !context_->update || !context_->gdi)
        return;
    const bool allow = outputAllow_.load();
    RECTANGLE_16 area = { 0, 0, static_cast<UINT16>(context_->gdi->width),
                          static_cast<UINT16>(context_->gdi->height) };
    const BOOL ok = IFCALLRESULT(TRUE, context_->update->SuppressOutput, context_, allow ? 1 : 0,
                                 allow ? &area : nullptr);
    HMLOGI("远端画面推送 %{public}s ok=%{public}d", allow ? "恢复" : "暂停", ok ? 1 : 0);
    if (allow && context_->input) {
        // 原地挪一下指针：远端不支持 SuppressOutput 时也保证有一次写，死连接能尽快暴露
        freerdp_input_send_mouse_event(context_->input, PTR_FLAGS_MOVE,
                                       static_cast<UINT16>(cursorX_.load()),
                                       static_cast<UINT16>(cursorY_.load()));
    }
}

bool RdpSession::RunEventLoop()
{
    while (!freerdp_shall_disconnect_context(context_)) {
        HANDLE handles[MAXIMUM_WAIT_OBJECTS] = {};
        DWORD count = freerdp_get_event_handles(context_, handles, MAXIMUM_WAIT_OBJECTS - 2);
        if (count == 0) {
            HMLOGE("freerdp_get_event_handles 失败");
            break;
        }
        handles[count++] = stopEvent_;
        handles[count++] = inputSignal_;

        // 有待下发的 resize 时用短超时轮询：去抖窗口期结束后即使远端无数据也能把
        // 待定尺寸发出去（否则要等下一个网络事件才会醒）
        const DWORD waitMs = resizePending_.load() ? 50 : INFINITE;
        const DWORD status = WaitForMultipleObjects(count, handles, FALSE, waitMs);
        if (status == WAIT_FAILED)
            break;
        if (StopRequested())
            return true;
        DrainInput();
        ApplyOutputIfPending();
        SendResizeIfPending();
        AdvertiseClipboardIfPending();
        if (!freerdp_check_event_handles(context_)) {
            if (freerdp_get_last_error(context_) == FREERDP_ERROR_SUCCESS)
                HMLOGW("会话事件处理失败");
            break;
        }
        // 本轮所有更新处理完后合并提交一帧（避免逐 EndPaint 重复 present）
        PresentIfDirty();
    }
    return StopRequested();
}

void RdpSession::NotifyState(SessionState state, const char* message)
{
    if (stateCb_)
        stateCb_(state, message ? message : "", stateCbUserData_);
}

void RdpSession::AttachWindow(OHNativeWindow* window, uint64_t width, uint64_t height)
{
    std::lock_guard<std::mutex> lock(windowMutex_);
    // buffer 几何 = 远端桌面尺寸，与 surface 尺寸无关；只有换了 surface 才需要重设
    // 几何/格式。此前每次 surfaceChanged 都置脏 → 外接显示器高频上报时每帧都
    // SET_BUFFER_GEOMETRY，缓冲队列反复重配，表现为画面闪烁。
    if (window_ != window)
        geometryDirty_ = true;
    window_ = window;
    surfaceWidth_ = width;
    surfaceHeight_ = height;
}

void RdpSession::DetachWindow()
{
    std::lock_guard<std::mutex> lock(windowMutex_);
    window_ = nullptr;
}

void RdpSession::OnDesktopResize(uint32_t w, uint32_t h)
{
    desktopWidth_.store(w);
    desktopHeight_.store(h);
    if (w > 0 && h > 0) {
        if (!cursorInit_.exchange(true)) {
            cursorX_.store(w / 2); // 首次：指针放中央
            cursorY_.store(h / 2);
        } else {
            cursorX_.store(std::min(cursorX_.load(), w - 1)); // 分辨率变小时收回屏内
            cursorY_.store(std::min(cursorY_.load(), h - 1));
        }
    }
    std::lock_guard<std::mutex> lock(windowMutex_);
    geometryDirty_ = true;
}

bool RdpSession::ResizeGdi(uint32_t w, uint32_t h)
{
    // gdi_resize 会释放并重建 primary_buffer（12MB 级大块，free 即归还内核）。
    // GFX 下本函数在 drdynvc 线程被调，而 RDP 主线程可能正在 PresentFrame 里整帧
    // memcpy 该缓冲——不互斥就是读已释放内存，表现为动态分辨率切换（手机点「全屏」、
    // 拖拽窗口、插拔显示器）时闪退。用 windowMutex_ 与 present 串行化。
    std::lock_guard<std::mutex> lock(windowMutex_);
    if (!gdi_resize(context_->gdi, w, h))
        return false;
    desktopWidth_.store(w);
    desktopHeight_.store(h);
    if (w > 0 && h > 0) {
        cursorX_.store(std::min(cursorX_.load(), w - 1));
        cursorY_.store(std::min(cursorY_.load(), h - 1));
    }
    geometryDirty_ = true;
    return true;
}

// ---- 动态分辨率（disp 显示控制）----

void RdpSession::RequestResize(uint32_t w, uint32_t h)
{
    if (w < DISPLAY_CONTROL_MIN_MONITOR_WIDTH || h < DISPLAY_CONTROL_MIN_MONITOR_HEIGHT)
        return;
    w &= ~1u; // 偶数对齐
    h &= ~1u;
    if (w > DISPLAY_CONTROL_MAX_MONITOR_WIDTH)
        w = DISPLAY_CONTROL_MAX_MONITOR_WIDTH;
    if (h > DISPLAY_CONTROL_MAX_MONITOR_HEIGHT)
        h = DISPLAY_CONTROL_MAX_MONITOR_HEIGHT;
    // 同尺寸重复请求直接忽略（外接显示器下系统可能风暴式上报 surfaceChanged）
    if (resizePending_.load() && pendingW_.load() == w && pendingH_.load() == h)
        return;
    pendingW_.store(w);
    pendingH_.store(h);
    resizeRequestMs_.store(NowMs()); // 去抖起点：尺寸稳定一段时间后才真正下发
    resizePending_.store(true);
    if (inputSignal_)
        SetEvent(inputSignal_); // 唤醒事件循环，在 RDP 线程内下发
}

void RdpSession::OnDispConnected(DispClientContext* disp)
{
    disp_ = disp; // 仅 RDP 线程访问
    HMLOGI("disp 显示控制通道 %{public}s", disp ? "已就绪（支持动态分辨率）" : "断开");
    if (disp_ && resizePending_.load())
        SetEvent(inputSignal_); // 通道就绪，尽快补发待定尺寸
}

void RdpSession::SendResizeIfPending()
{
    if (!resizePending_.load())
        return;
    // 通道未就绪时保留 pending（OnDispConnected 就绪后补发），不能先消费标志再返回
    if (!disp_ || !disp_->SendMonitorLayout)
        return;
    // 去抖：窗口动画/显示器插拔期间尺寸连续变化，等稳定 200ms 再下发，
    // 避免高频 SendMonitorLayout 让远端桌面反复重排（表现为整屏闪烁）
    if (NowMs() - resizeRequestMs_.load() < 200)
        return;
    resizePending_.store(false);
    const uint32_t w = pendingW_.load();
    const uint32_t h = pendingH_.load();
    if (w < DISPLAY_CONTROL_MIN_MONITOR_WIDTH || h < DISPLAY_CONTROL_MIN_MONITOR_HEIGHT)
        return;
    // 与远端当前尺寸一致则跳过，避免无谓往返
    if (w == desktopWidth_.load() && h == desktopHeight_.load())
        return;

    DISPLAY_CONTROL_MONITOR_LAYOUT layout = {};
    layout.Flags = DISPLAY_CONTROL_MONITOR_PRIMARY;
    layout.Left = 0;
    layout.Top = 0;
    layout.Width = w;
    layout.Height = h;
    layout.Orientation = 0; // ORIENTATION_LANDSCAPE
    layout.DesktopScaleFactor = layoutScale_;
    layout.DeviceScaleFactor = 100;
    layout.PhysicalWidth = 0;
    layout.PhysicalHeight = 0;
    const UINT rc = disp_->SendMonitorLayout(disp_, 1, &layout);
    if (rc != 0)
        HMLOGW("disp SendMonitorLayout 失败: %{public}u", rc);
    else
        HMLOGI("disp 请求远端分辨率 %{public}ux%{public}u", w, h);
}

// ---- 共享剪贴板（cliprdr）----

void RdpSession::SetClipCallback(ClipCallback cb, void* userData)
{
    clipCb_ = cb;
    clipCbUserData_ = userData;
}

void RdpSession::SetClipImageCallback(ClipImageCallback cb, void* userData)
{
    clipImageCb_ = cb;
    clipImageCbUserData_ = userData;
}

void RdpSession::SetLocalClipboardText(const char* utf8Text)
{
    {
        std::lock_guard<std::mutex> lock(clipMutex_);
        localClipUtf8_ = utf8Text ? utf8Text : "";
        haveLocalClip_ = !localClipUtf8_.empty();
    }
    advertisePending_.store(true);
    if (inputSignal_)
        SetEvent(inputSignal_); // 唤醒事件循环，在 RDP 线程内广告
}

void RdpSession::SetLocalClipboardImage(const uint8_t* pngData, size_t len)
{
    {
        std::lock_guard<std::mutex> lock(clipMutex_);
        if (pngData && len > 0) {
            localClipImagePng_.assign(pngData, pngData + len);
            haveLocalClipImage_ = true;
        } else {
            localClipImagePng_.clear();
            haveLocalClipImage_ = false;
        }
    }
    HMLOGI("剪贴板: 本地图片 %{public}zu 字节 have=%{public}d", len, (int)(pngData && len > 0));
    advertisePending_.store(true);
    if (inputSignal_)
        SetEvent(inputSignal_);
}

void RdpSession::OnCliprdrConnected(CliprdrClientContext* cliprdr)
{
    cliprdr_ = cliprdr; // 仅 RDP 线程访问
    if (!cliprdr_)
        return;
    cliprdr_->custom = this;
    cliprdr_->MonitorReady = HmCliprdrMonitorReady;
    cliprdr_->ServerCapabilities = HmCliprdrServerCapabilities;
    cliprdr_->ServerFormatList = HmCliprdrServerFormatList;
    cliprdr_->ServerFormatDataRequest = HmCliprdrServerFormatDataRequest;
    cliprdr_->ServerFormatDataResponse = HmCliprdrServerFormatDataResponse;
}

void RdpSession::OnCliprdrDisconnected()
{
    cliprdr_ = nullptr;
}

void RdpSession::SendClipboardFormatList()
{
    if (!cliprdr_ || !cliprdr_->ClientFormatList)
        return;
    bool haveText = false;
    bool haveImage = false;
    {
        std::lock_guard<std::mutex> lock(clipMutex_);
        haveText = haveLocalClip_;
        haveImage = haveLocalClipImage_;
    }
    char pngName[] = "PNG"; // 栈上即可，ClientFormatList 同步消费
    CLIPRDR_FORMAT fmts[2] = {};
    uint32_t n = 0;
    if (haveText) {
        fmts[n].formatId = CF_UNICODETEXT;
        fmts[n].formatName = nullptr;
        n++;
    }
    if (haveImage) {
        fmts[n].formatId = kClipPngFormatId;
        fmts[n].formatName = pngName;
        n++;
    }
    CLIPRDR_FORMAT_LIST list = {};
    list.numFormats = n;
    list.formats = n > 0 ? fmts : nullptr;
    cliprdr_->ClientFormatList(cliprdr_, &list);
    HMLOGI("剪贴板: 广告格式 text=%{public}d image=%{public}d", (int)haveText, (int)haveImage);
}

bool RdpSession::CopyLocalClipboardUtf8(std::string& out)
{
    std::lock_guard<std::mutex> lock(clipMutex_);
    if (!haveLocalClip_)
        return false;
    out = localClipUtf8_;
    return true;
}

bool RdpSession::CopyLocalClipboardImage(std::vector<uint8_t>& out)
{
    std::lock_guard<std::mutex> lock(clipMutex_);
    if (!haveLocalClipImage_)
        return false;
    out = localClipImagePng_;
    return true;
}

void RdpSession::DeliverRemoteClipboard(const std::string& utf8)
{
    if (clipCb_)
        clipCb_(utf8.c_str(), clipCbUserData_);
}

void RdpSession::DeliverRemoteClipboardImage(const uint8_t* data, size_t len)
{
    if (clipImageCb_ && data && len > 0)
        clipImageCb_(data, len, clipImageCbUserData_);
}

void RdpSession::AdvertiseClipboardIfPending()
{
    if (!advertisePending_.exchange(false))
        return;
    SendClipboardFormatList();
}

// ---- 输入注入 ----

void RdpSession::PushInput(const InputEvent& event)
{
    if (!running_.load())
        return;
    // 移动/按键事件带的坐标就是指针新位置（滚轮的坐标只是“在哪滚”，不动指针）。
    // 两个 exchange 必须各自求值后再比较：写成 `x.exchange(..)!=.. || y.exchange(..)!=..`
    // 会被 || 短路——X 一变就跳过 Y 的 exchange，cursorY_ 长期停在旧值，表现为本地光标
    // 上下不动、下次按下 SyncCursor 取到陈旧 Y 后指针突然跳一下（左右却始终正常）。
    if (event.kind == InputEvent::Kind::Mouse && (event.flags & PTR_FLAGS_WHEEL) == 0) {
        const uint16_t prevX = cursorX_.exchange(event.x);
        const uint16_t prevY = cursorY_.exchange(event.y);
        if ((prevX != event.x || prevY != event.y) && cursorOverlay_.load())
            presentPending_.store(true); // 画面没变也要重提交一帧，光标才会动
    }
    {
        std::lock_guard<std::mutex> lock(inputMutex_);
        if (inputQueue_.size() > 512) // 背压：丢弃最旧的移动事件
            inputQueue_.pop_front();
        inputQueue_.push_back(event);
    }
    if (inputSignal_)
        SetEvent(inputSignal_);
}

void RdpSession::DrainInput()
{
    rdpInput* input = context_ ? context_->input : nullptr;
    if (!input)
        return;
    for (;;) {
        InputEvent event;
        {
            std::lock_guard<std::mutex> lock(inputMutex_);
            if (inputQueue_.empty())
                return;
            event = inputQueue_.front();
            inputQueue_.pop_front();
        }
        switch (event.kind) {
            case InputEvent::Kind::Mouse:
                freerdp_input_send_mouse_event(input, event.flags, event.x, event.y);
                break;
            case InputEvent::Kind::Scancode: {
                UINT16 flags = event.down ? KBD_FLAGS_DOWN : KBD_FLAGS_RELEASE;
                if (event.extended)
                    flags |= KBD_FLAGS_EXTENDED;
                freerdp_input_send_keyboard_event(input, flags, static_cast<UINT8>(event.code));
                break;
            }
            case InputEvent::Kind::Unicode:
                freerdp_input_send_unicode_keyboard_event(input, 0, event.code);
                freerdp_input_send_unicode_keyboard_event(input, KBD_FLAGS_RELEASE, event.code);
                break;
        }
    }
}

bool RdpSession::MapToDesktop(float sx, float sy, uint16_t& dx, uint16_t& dy)
{
    const uint32_t dw = desktopWidth_.load();
    const uint32_t dh = desktopHeight_.load();
    uint64_t sw = 0;
    uint64_t sh = 0;
    {
        std::lock_guard<std::mutex> lock(windowMutex_);
        sw = surfaceWidth_;
        sh = surfaceHeight_;
    }
    if (dw == 0 || dh == 0 || sw == 0 || sh == 0)
        return false;
    float fx = sx * static_cast<float>(dw) / static_cast<float>(sw);
    float fy = sy * static_cast<float>(dh) / static_cast<float>(sh);
    fx = std::max(0.0f, std::min(fx, static_cast<float>(dw - 1)));
    fy = std::max(0.0f, std::min(fy, static_cast<float>(dh - 1)));
    dx = static_cast<uint16_t>(fx);
    dy = static_cast<uint16_t>(fy);
    return true;
}

void RdpSession::SendPointer(uint16_t flags, float surfaceX, float surfaceY)
{
    InputEvent event = {};
    event.kind = InputEvent::Kind::Mouse;
    event.flags = flags;
    if (!MapToDesktop(surfaceX, surfaceY, event.x, event.y))
        return;
    PushInput(event);
}

void RdpSession::SendPointerDesktop(uint16_t flags, uint16_t desktopX, uint16_t desktopY)
{
    InputEvent event = {};
    event.kind = InputEvent::Kind::Mouse;
    event.flags = flags;
    event.x = desktopX;
    event.y = desktopY;
    PushInput(event);
}

void RdpSession::SendWheel(int32_t delta, float surfaceX, float surfaceY)
{
    uint16_t dx = 0;
    uint16_t dy = 0;
    MapToDesktop(surfaceX, surfaceY, dx, dy);
    SendWheelDesktop(delta, dx, dy);
}

void RdpSession::SendWheelDesktop(int32_t delta, uint16_t desktopX, uint16_t desktopY)
{
    InputEvent event = {};
    event.kind = InputEvent::Kind::Mouse;
    event.x = desktopX;
    event.y = desktopY;

    int32_t remaining = delta;
    while (remaining != 0) {
        const int32_t step = std::max(-255, std::min(255, remaining));
        remaining -= step;
        // 滚动量为 9 位二补码（负值自带 PTR_FLAGS_WHEEL_NEGATIVE 位）
        const uint16_t magnitude =
            static_cast<uint16_t>((step >= 0 ? step : 0x200 + step) & WheelRotationMask);
        event.flags = PTR_FLAGS_WHEEL | magnitude;
        PushInput(event);
    }
}

void RdpSession::SendScancode(uint16_t scancode, bool extended, bool down)
{
    InputEvent event = {};
    event.kind = InputEvent::Kind::Scancode;
    event.code = scancode;
    event.extended = extended;
    event.down = down;
    PushInput(event);
}

void RdpSession::SendUnicode(uint16_t utf16Unit)
{
    InputEvent event = {};
    event.kind = InputEvent::Kind::Unicode;
    event.code = utf16Unit;
    PushInput(event);
}

void RdpSession::MarkDirty(int32_t x, int32_t y, int32_t w, int32_t h)
{
    // 提交时整帧拷贝+整帧 damage（见 PresentFrame），这里只需标记“本轮有更新”。
    // GFX 下 EndPaint 在 drdynvc 线程触发，标志必须是原子的。
    if (w <= 0 || h <= 0)
        return;
    presentPending_.store(true);
}

void RdpSession::PresentIfDirty()
{
    // 先消费标志再提交：拷贝期间到达的新帧会重新置位，下一轮补提交不丢帧
    if (!presentPending_.exchange(false))
        return;
    PresentFrame();
}

// ---- 本地指针合成 ----

void RdpSession::SetCursorOverlay(bool on)
{
    if (cursorOverlay_.exchange(on) == on)
        return;
    RequestPresent(); // 开/关都要重画一帧：开了画上去，关了擦掉
}

void RdpSession::RequestPresent()
{
    presentPending_.store(true);
    if (inputSignal_)
        SetEvent(inputSignal_); // 唤醒事件循环，别等下一个网络事件
}

void RdpSession::OnPointerSet(const HmPointer* pointer)
{
    {
        std::lock_guard<std::mutex> lock(cursorMutex_);
        pointer_ = pointer;
        pointerHidden_ = false;
    }
    if (cursorOverlay_.load())
        RequestPresent();
}

void RdpSession::OnPointerSetNull()
{
    {
        std::lock_guard<std::mutex> lock(cursorMutex_);
        pointer_ = nullptr;
        pointerHidden_ = true;
    }
    if (cursorOverlay_.load())
        RequestPresent();
}

void RdpSession::OnPointerSetDefault()
{
    {
        std::lock_guard<std::mutex> lock(cursorMutex_);
        pointer_ = nullptr;
        pointerHidden_ = false;
    }
    if (cursorOverlay_.load())
        RequestPresent();
}

void RdpSession::OnPointerPosition(uint32_t x, uint32_t y)
{
    cursorX_.store(x);
    cursorY_.store(y);
    if (cursorOverlay_.load())
        RequestPresent();
}

void RdpSession::OnPointerFree(const HmPointer* pointer)
{
    std::lock_guard<std::mutex> lock(cursorMutex_);
    if (pointer_ == pointer)
        pointer_ = nullptr; // 缓存淘汰了当前形状：退回默认箭头，别悬空
}

void RdpSession::EnsureDefaultCursor()
{
    if (!defaultCursor_.empty())
        return;
    // 远端按 DesktopScaleFactor 放大它自己的光标，内置箭头也按同比例整数放大才不显得小
    const uint32_t k = std::max(1u, (layoutScale_ + 50) / 100);
    defaultCursorW_ = kArrowW * k;
    defaultCursorH_ = kArrowH * k;
    defaultCursor_.assign(4ull * defaultCursorW_ * defaultCursorH_, 0);
    for (uint32_t y = 0; y < defaultCursorH_; y++) {
        for (uint32_t x = 0; x < defaultCursorW_; x++) {
            const char c = kArrowRows[y / k][x / k];
            if (c == '.')
                continue;
            uint8_t* px = defaultCursor_.data() + 4ull * (y * defaultCursorW_ + x);
            const uint8_t v = (c == 'X') ? 0 : 0xFF;
            px[0] = v; // B
            px[1] = v; // G
            px[2] = v; // R
            px[3] = 0xFF;
        }
    }
}

void RdpSession::DrawCursor(uint8_t* dst, uint32_t dstStride, int32_t frameW, int32_t frameH)
{
    std::lock_guard<std::mutex> lock(cursorMutex_);
    if (pointerHidden_)
        return;
    const uint8_t* src = nullptr;
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t hotX = 0;
    uint32_t hotY = 0;
    if (pointer_ && pointer_->bgra) {
        src = pointer_->bgra;
        w = pointer_->base.width;
        h = pointer_->base.height;
        hotX = pointer_->base.xPos;
        hotY = pointer_->base.yPos;
    } else {
        EnsureDefaultCursor();
        src = defaultCursor_.data();
        w = defaultCursorW_;
        h = defaultCursorH_;
    }
    if (!src || w == 0 || h == 0)
        return;
    const int32_t originX = static_cast<int32_t>(cursorX_.load()) - static_cast<int32_t>(hotX);
    const int32_t originY = static_cast<int32_t>(cursorY_.load()) - static_cast<int32_t>(hotY);
    const rdpGdi* gdi = context_->gdi;
    const uint32_t dstFormat = gdi ? gdi->dstFormat : PIXEL_FORMAT_RGBX32;
    for (uint32_t sy = 0; sy < h; sy++) {
        const int32_t dy = originY + static_cast<int32_t>(sy);
        if (dy < 0 || dy >= frameH)
            continue;
        for (uint32_t sx = 0; sx < w; sx++) {
            const int32_t dx = originX + static_cast<int32_t>(sx);
            if (dx < 0 || dx >= frameW)
                continue;
            const uint8_t* sp = src + 4ull * (sy * w + sx);
            const uint32_t a = sp[3];
            if (a == 0)
                continue;
            uint8_t* dp = dst + static_cast<size_t>(dy) * dstStride + 4ull * dx;
            uint8_t r = 0;
            uint8_t g = 0;
            uint8_t b = 0;
            if (a == 0xFF) {
                r = sp[2];
                g = sp[1];
                b = sp[0];
            } else {
                // 直通 alpha 混合（光标边缘抗锯齿像素）
                uint8_t dr = 0;
                uint8_t dg = 0;
                uint8_t db = 0;
                uint8_t da = 0;
                FreeRDPSplitColor(FreeRDPReadColor(dp, dstFormat), dstFormat, &dr, &dg, &db, &da, nullptr);
                r = static_cast<uint8_t>((sp[2] * a + dr * (255 - a)) / 255);
                g = static_cast<uint8_t>((sp[1] * a + dg * (255 - a)) / 255);
                b = static_cast<uint8_t>((sp[0] * a + db * (255 - a)) / 255);
            }
            FreeRDPWriteColor(dp, dstFormat, FreeRDPGetColor(dstFormat, r, g, b, 0xFF));
        }
    }
}

bool RdpSession::PresentFrame()
{
    std::lock_guard<std::mutex> lock(windowMutex_);
    // gdi 字段与 primary_buffer 的读取必须在锁内：ResizeGdi（drdynvc 线程）持同一把锁
    // 换缓冲，锁外读到的指针可能已释放
    rdpGdi* gdi = context_->gdi;
    if (!gdi || !gdi->primary_buffer)
        return false;

    if (!window_)
        return true; // surface 未就绪时静默丢帧

    const int32_t width = gdi->width;
    const int32_t height = gdi->height;

    if (geometryDirty_) {
        // buffer 尺寸 = 远端桌面尺寸，合成器负责缩放到 surface
        HMLOGI("buffer 几何 %{public}dx%{public}d -> surface %{public}llux%{public}llu", width, height,
               static_cast<unsigned long long>(surfaceWidth_), static_cast<unsigned long long>(surfaceHeight_));
        OH_NativeWindow_NativeWindowHandleOpt(window_, SET_BUFFER_GEOMETRY, width, height);
        OH_NativeWindow_NativeWindowHandleOpt(window_, SET_FORMAT, NATIVEBUFFER_PIXEL_FMT_RGBX_8888);
        geometryDirty_ = false;
    }

    OHNativeWindowBuffer* buffer = nullptr;
    int fenceFd = -1;
    if (OH_NativeWindow_NativeWindowRequestBuffer(window_, &buffer, &fenceFd) != 0 || !buffer) {
        HMLOGW("RequestBuffer 失败");
        return false;
    }
    if (fenceFd >= 0) {
        struct pollfd pfd = { fenceFd, POLLIN, 0 };
        poll(&pfd, 1, 100);
        close(fenceFd);
        fenceFd = -1;
    }

    BufferHandle* handle = OH_NativeWindow_GetBufferHandleFromNative(buffer);
    if (!handle) {
        OH_NativeWindow_NativeWindowAbortBuffer(window_, buffer);
        return false;
    }

    void* mapped = mmap(nullptr, handle->size, PROT_READ | PROT_WRITE, MAP_SHARED, handle->fd, 0);
    if (mapped == MAP_FAILED) {
        OH_NativeWindow_NativeWindowAbortBuffer(window_, buffer);
        return false;
    }

    // NativeWindow 多缓冲轮转，缓冲内容不保证，整帧拷贝保证正确性；
    // 脏区仅用于 FlushBuffer 的 damage 提示（减少合成器/显示带宽）
    const uint8_t* src = gdi->primary_buffer;
    uint8_t* dst = static_cast<uint8_t*>(mapped);
    const uint32_t srcStride = gdi->stride;
    const uint32_t dstStride = static_cast<uint32_t>(handle->stride);
    const uint32_t copyW = static_cast<uint32_t>(width) * 4u;
    const int32_t copyH = std::min<int32_t>(height, handle->height);
    if (srcStride == dstStride && static_cast<int32_t>(handle->height) >= height) {
        memcpy(dst, src, static_cast<size_t>(srcStride) * height);
    } else {
        for (int32_t y = 0; y < copyH; y++)
            memcpy(dst + static_cast<size_t>(y) * dstStride, src + static_cast<size_t>(y) * srcStride,
                   std::min(copyW, dstStride));
    }

    // 触控板模式：把指针叠到输出缓冲上（不碰 gdi 的 primary_buffer，脏区逻辑不受影响）
    if (cursorOverlay_.load())
        DrawCursor(dst, dstStride, std::min<int32_t>(width, static_cast<int32_t>(dstStride / 4u)), copyH);

    munmap(mapped, handle->size);

    // damage 一律整缓冲（rects=null）：缓冲内容本就是整帧拷贝，部分刷新提示只是
    // 合成器优化；外接显示器/镜像合成路径对部分 damage 的处理不可靠（表现为闪烁、
    // 残影交替），整帧提交把这一类合成器差异全部排除。
    Region region = {};
    region.rects = nullptr;
    region.rectNumber = 0;
    if (OH_NativeWindow_NativeWindowFlushBuffer(window_, buffer, -1, region) != 0) {
        HMLOGW("FlushBuffer 失败");
        return false;
    }

    // 提交频率诊断：每 5 秒一行。若外接屏下这里帧数异常高（如 >100/5s 且画面在闪），
    // 说明有事件风暴在驱动重绘，日志可直接定位来源。
    presentCount_++;
    const uint64_t now = NowMs();
    if (presentLogMs_ == 0)
        presentLogMs_ = now;
    if (now - presentLogMs_ >= 5000) {
        HMLOGI("present %{public}u 帧 / %{public}llu ms，桌面 %{public}dx%{public}d",
               presentCount_, static_cast<unsigned long long>(now - presentLogMs_), width, height);
        presentCount_ = 0;
        presentLogMs_ = now;
    }
    return true;
}

} // namespace hmrdp
