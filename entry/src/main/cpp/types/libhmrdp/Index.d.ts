export interface ConnectConfig {
  host: string;
  port?: number;
  username: string;
  password: string;
  domain?: string;
  /** 远端桌面分辨率；0 或缺省 = 跟随 surface 尺寸 */
  width?: number;
  height?: number;
  /** Windows 显示缩放百分比 [100, 500] */
  scale?: number;
  /** 1 = 启用动态分辨率（disp 通道，远端跟随本机窗口） */
  dynamic?: number;
  /** 磁盘重定向：把本地目录挂成远端网络盘（name=盘名, path=本地绝对路径） */
  drives?: Array<{ name: string; path: string }>;
}

export interface CertRequest {
  host: string;
  port: number;
  commonName: string;
  subject: string;
  issuer: string;
  fingerprint: string;
  /** true = 证书与之前不一致（可能存在风险） */
  changed: boolean;
}

/**
 * state: 0 连接中 / 1 已连接 / 2 已断开（message 为错误信息，正常断开为空）
 * onCert: 服务器证书需要确认时回调，必须调用 respondCert() 应答，否则 120s 后按拒绝处理
 * onClip: （可选）远端剪贴板文本变更时回调，用于写入本地系统剪贴板
 * onClipImage: （可选）远端剪贴板图片(PNG)变更时回调，bytes 为 PNG 字节
 */
export const connect: (config: ConnectConfig, onState: (state: number, message: string) => void,
  onCert: (request: CertRequest) => void, onClip?: (text: string) => void,
  onClipImage?: (bytes: Uint8Array) => void) => boolean;
export const disconnect: () => void;
/** 动态分辨率：请求远端桌面尺寸（一般由原生随 surface 变化自动调用） */
export const requestResize: (width: number, height: number) => void;
/** 本地剪贴板文本变更时调用，向远端广告文本格式 */
export const setClipboardText: (text: string) => void;
/** 本地剪贴板图片变更时调用（PNG 字节），向远端广告图片格式 */
export const setClipboardImage: (bytes: Uint8Array) => void;
/** 开/关物理键盘全局拦截（把含 Win 的全键盘转发远端）。返回是否处于拦截态；
 *  需受限权限 INTERCEPT_INPUT_EVENT，未授权时恒 false（自动降级到系统键菜单/普通按键）。 */
export const setKeyInterception: (enable: boolean) => boolean;
/** 返回鸿蒙桌面热键：mods 位掩码 1=Ctrl 2=Alt 4=Shift，keyCode 为 OHOS 键码（KeyCode 枚举值）。
 *  命中的按键被本地消费、不转发远端，并回调 onTrigger（用于最小化回桌面）。
 *  mods 或 keyCode 传 0 = 关闭。 */
export const setDesktopHotkey: (mods: number, keyCode: number, onTrigger?: () => void) => void;
/** 开/关触摸→鼠标映射 */
export const setTouchEnabled: (enable: boolean) => void;
/** PC/2in1：触摸映射只认触摸屏来源（物理鼠标/触控板走鼠标回调，避免双击） */
export const setTouchScreenOnly: (on: boolean) => void;
/** 切到后台时 false：远端暂停推送画面；回前台时 true：恢复并整屏重绘（顺带探测连接是否已断） */
export const setDisplayUpdates: (allow: boolean) => void;
/** 鼠标滚轮（delta 正值向上，单位为标准滚轮档） */
export const sendWheel: (delta: number, x: number, y: number) => void;
/** 应答证书确认：0=拒绝 1=永久接受 2=仅本次接受 */
export const respondCert: (decision: number) => void;
/** 缩放/平移手势进行中时置 true，暂停触摸转鼠标，避免手势与点击互相干扰 */
export const setGestureActive: (active: boolean) => void;
/** 触摸操作模式：false 直接触摸（点哪是哪），true 触控板（相对指针） */
export const setTouchMode: (trackpad: boolean) => void;

/** 当前单指按住状态，供 ArkTS 画长按进度圈。
 *  会话期间需持续轮询：它同时推进触控板模式「轻点暂扣」的计时，不调的话轻点要等下次按下才发出 */
export interface TouchHold {
  /** 按住且未明显漂移的毫秒数；< 0 表示当前没有这样的按住 */
  ms: number;
  /** 按下点（surface 像素） */
  x: number;
  y: number;
  /** 远端指针位置（占远端桌面宽/高的比例 0~1）；未连接或未知时为 -1 */
  cursorFx: number;
  cursorFy: number;
}

export const getTouchHold: () => TouchHold;

/** 键盘弹出时（直接触摸模式）单指拖动改为上推画面：不再落左键拖拽，轻点/长按照旧 */
export const setViewPan: (on: boolean) => void;
/** 单指上推画面的进度回调。phase 0=开始 1=进行中 2=结束；dyPx = 手指相对按下点的屏幕纵向位移（px）。
 *  会话断开后自动摘掉，重连需重新设置；不传 = 摘掉 */
export const setViewPanCallback: (cb?: (phase: number, dyPx: number) => void) => void;

/** 长按计时满：在当前位置发一次右键（坐标为 surface 像素；触控板模式下忽略坐标，
 *  右键落在虚拟指针处）。发完本次触摸序列作废，抬起时不再补左键单击。 */
export const sendLongPressRightClick: (surfaceX: number, surfaceY: number) => void;
export const getVersion: () => string;
/** 发送一个 UTF-16 码元（按下+抬起），用于软键盘文本输入 */
export const sendUnicode: (utf16Unit: number) => void;
/** 发送 PS/2 扫描码（如 Backspace=0x0E, Enter=0x1C） */
export const sendScancode: (scancode: number, extended: boolean, down: boolean) => void;
