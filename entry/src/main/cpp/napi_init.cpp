// entry/src/main/cpp/napi_init.cpp
#include "napi/native_api.h"
#include <ace/xcomponent/native_interface_xcomponent.h>
#include <native_window/external_window.h>
#include <vulkan/vulkan.h>       // ★ 用 Vulkan 替代 EGL/GLES
#include <hilog/log.h>
#include <dlfcn.h>
#include <string>
#include <thread>
#include <atomic>
#include <vector>
#include <mutex>
#include <unordered_map>

#undef  LOG_TAG
#define LOG_TAG "BlenderOHOS_NAPI"
#define LOGI(f,...) OH_LOG_INFO (LOG_APP, f, ##__VA_ARGS__)
#define LOGE(f,...) OH_LOG_ERROR(LOG_APP, f, ##__VA_ARGS__)

// ─────────────── Blender SO API ───────────────
typedef int  (*FnInit)(int, const char**);
typedef void (*FnStep)(void);
typedef int  (*FnIsRun)(void);
typedef void (*FnExit)(void);
typedef void (*FnSetNativeWindow)(void*, uint32_t, uint32_t);
typedef void (*FnOnPointerEvent)(int kind, int button, float x, float y);
typedef void (*FnOnSurfaceResize)(uint32_t, uint32_t);
typedef void (*FnOnKeyEvent)(int action, int keyCode, int metaState);
typedef void (*FnSetSubWindowHooks)(void (*)(int, int, int, const char *), void (*)(int)); 
typedef void (*FnOnSubSurfaceReady)(int, void *, uint32_t, uint32_t); 
typedef void (*FnOnSubClosed)(int); 
typedef void (*FnOnPointerW)(int, int, int, float, float); 
typedef void (*FnOnKeyW)(int, int, int, int); 
typedef void (*FnOnResizeW)(int, uint32_t, uint32_t); 

struct BlenderAPI {
    void*             handle          = nullptr;
    FnInit            Init            = nullptr;
    FnStep            Step            = nullptr;
    FnIsRun           IsRun           = nullptr;
    FnExit            Exit            = nullptr;
    FnSetNativeWindow SetNativeWindow = nullptr;
    FnOnPointerEvent  OnPointerEvent  = nullptr;
    FnOnSurfaceResize OnSurfaceResize = nullptr;
    FnOnKeyEvent      OnKeyEvent      = nullptr;
} g_blender;

struct BlenderAPI2 { 
  FnSetSubWindowHooks SetSubWindowHooks = nullptr; 
  FnOnSubSurfaceReady OnSubSurfaceReady = nullptr; 
  FnOnSubClosed       OnSubClosed       = nullptr; 
  FnOnPointerW        OnPointerW        = nullptr; 
  FnOnKeyW            OnKeyW            = nullptr; 
  FnOnResizeW         OnResizeW         = nullptr; 
} g_blender2;

static bool LoadBlenderByOrder() {
    LOGI("========== dlopen (Vulkan build) ==========");

    std::vector<std::string> libs = {
        "libc++_shared.so",
        "libz.so",
        "liblzma.so",
        "libdeflate.so.0",
        "libzstd.so.1",
        "libpng.so",
        "libjpeg.so.62",
        "libwebp.so.7",
        "libtiff.so.6",
        "libImath.so",
        "libIex.so",
        "libIlmThread.so",
        "libOpenEXR.so",
        "libOpenImageIO_Util.so",
        "libOpenImageIO.so",
        "libvulkan.so",
        "libblender.so"
    };

    void* blender_handle = nullptr;
    for (const auto& name : libs) {
        void* h = dlopen(name.c_str(), RTLD_LAZY | RTLD_GLOBAL);
        if (h) {
            LOGI("✅ dlopen OK: %{public}s", name.c_str());
            if (name == "libblender.so") blender_handle = h;
        } else {
            const char* err = dlerror();
            LOGE("❌ dlopen FAIL: %{public}s -> %{public}s",
                 name.c_str(), err ? err : "unknown");
            if (name == "libblender.so" || name == "libvulkan.so") return false;
        }
    }
    if (!blender_handle) return false;
    g_blender.handle = blender_handle;

    #define SYM(x, T, n) do { \
        g_blender.x = (T)dlsym(g_blender.handle, n); \
        if (!g_blender.x) { LOGE("❌ dlsym %{public}s FAIL", n); return false; } \
        else { LOGI("✅ dlsym OK: %{public}s", n); } } while(0)

    SYM(Init,            FnInit,            "Blender_Init");
    SYM(Step,            FnStep,            "Blender_Step");
    SYM(IsRun,           FnIsRun,           "Blender_IsRunning");
    SYM(Exit,            FnExit,            "Blender_Exit");
    SYM(SetNativeWindow, FnSetNativeWindow, "Blender_SetNativeWindow");
    SYM(OnPointerEvent,  FnOnPointerEvent,  "Blender_OnPointerEvent");
    SYM(OnSurfaceResize, FnOnSurfaceResize, "Blender_OnSurfaceResize");
    SYM(OnKeyEvent,      FnOnKeyEvent,      "Blender_OnKeyEvent");
    #undef SYM
    
    #define SYM2(x, T, n) do { \
        g_blender2.x = (T)dlsym(g_blender.handle, n); \
        if (!g_blender2.x) LOGE("dlsym %{public}s FAIL", n); \
        else LOGI("dlsym OK: %{public}s", n); } while(0)
    
    SYM2(SetSubWindowHooks, FnSetSubWindowHooks, "Blender_SetSubWindowHooks");
    SYM2(OnSubSurfaceReady, FnOnSubSurfaceReady, "Blender_OnSubWindowSurfaceReady");
    SYM2(OnSubClosed,       FnOnSubClosed,       "Blender_OnSubWindowClosed");
    SYM2(OnPointerW,        FnOnPointerW,        "Blender_OnPointerEventW");
    SYM2(OnKeyW,            FnOnKeyW,            "Blender_OnKeyEventW");
    SYM2(OnResizeW,         FnOnResizeW,         "Blender_OnSurfaceResizeW");
    #undef SYM2
    return true;
}

// ─────────────── 渲染上下文 ───────────────────────────────
struct RenderCtx {
    OHNativeWindow*   win = nullptr;
    uint32_t          w   = 0;
    uint32_t          h   = 0;
    std::atomic<bool> running{false};
    std::atomic<bool> inited {false};
} g_rc;

// --
static std::atomic<bool> g_hooks_installed{false};
static void try_install_subwindow_hooks(const char *from);

// ──────── datafiles 就绪信号 ──────────────────────────────
static std::atomic<bool> g_datafiles_ready{false};
static napi_value NotifyDatafilesReady(napi_env /*env*/, napi_callback_info /*info*/) {
    g_datafiles_ready = true;
    LOGI("notifyDatafilesReady: C++ side received signal.");
    return nullptr;
}

static napi_value IsBlenderReady(napi_env env, napi_callback_info /*info*/) {
    napi_value result;
    napi_get_boolean(env, g_rc.inited.load(), &result);
    return result;
}

// ─────────────── 验证 Vulkan loader 可用 + 能看到 OHOS 扩展 ───────────────
static bool ProbeVulkan() {
    auto vkGetInstanceProcAddr_fn =
        (PFN_vkGetInstanceProcAddr)dlsym(RTLD_DEFAULT, "vkGetInstanceProcAddr");
    if (!vkGetInstanceProcAddr_fn) {
        LOGE("vkGetInstanceProcAddr not found (libvulkan.so missing?)");
        return false;
    }

    auto vkEnumerateInstanceExtensionProperties_fn =
        (PFN_vkEnumerateInstanceExtensionProperties)
        vkGetInstanceProcAddr_fn(nullptr, "vkEnumerateInstanceExtensionProperties");
    if (!vkEnumerateInstanceExtensionProperties_fn) {
        LOGE("vkEnumerateInstanceExtensionProperties FAIL");
        return false;
    }

    uint32_t cnt = 0;
    vkEnumerateInstanceExtensionProperties_fn(nullptr, &cnt, nullptr);
    std::vector<VkExtensionProperties> props(cnt);
    vkEnumerateInstanceExtensionProperties_fn(nullptr, &cnt, props.data());

    bool hasSurface = false, hasOhosSurface = false;
    for (auto& p : props) {
        LOGI("  VK ext: %{public}s", p.extensionName);
        if (std::string(p.extensionName) == "VK_KHR_surface")  hasSurface = true;
        if (std::string(p.extensionName) == "VK_OHOS_surface") hasOhosSurface = true;
    }
    if (!hasSurface || !hasOhosSurface) {
        LOGE("Vulkan ext missing: KHR_surface=%d OHOS_surface=%d",
             hasSurface, hasOhosSurface);
        return false;
    }
    LOGI("Vulkan probe OK: KHR_surface + OHOS_surface present.");
    return true;
}

// ─────────────── 渲染线程 ───────────────
static std::thread g_renderThread;

static void RenderThreadMain() {
    LOGI(">>> RenderThread enter (Vulkan manual management)");

    if (!ProbeVulkan()) {
        LOGE("Vulkan not usable on this device.");
        return;
    }
    
    // ★ 等待 ArkTS 通知 datafiles 已就绪（最多等 30s）
    int waited_ms = 0;
    while (!g_datafiles_ready.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        waited_ms += 50;
        if (waited_ms % 2000 == 0) {
            LOGI("RenderThread: waiting for datafiles... (%{public}d ms)", waited_ms);
        }
        if (waited_ms >= 30000) {
            LOGE("RenderThread: datafiles wait timeout! Proceeding anyway.");
            break;
        }
    }
    LOGI("RenderThread: datafiles ready, proceeding to Init.");

    g_blender.SetNativeWindow(g_rc.win, g_rc.w, g_rc.h);

    const char* argv[] = { "blender", "--factory-startup",
                           "--gpu-backend", "vulkan", nullptr };
    int ret = g_blender.Init(4, argv);
    LOGI("Blender_Init returned %{public}d", ret);
    g_rc.inited = (ret == 0);

    try_install_subwindow_hooks("RenderThreadMain");

    while (g_rc.running.load()) {
        if (g_rc.inited && g_blender.IsRun()) {
            /* 手动调用 Step，Vulkan 渲染到你的 OHNativeWindow */
            g_blender.Step();
            /* 手动 present（如果需要） */
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    }

    if (g_rc.inited && g_blender.Exit) g_blender.Exit();
    LOGI("<<< RenderThread exit");
}

// ─────────────── XComponent 回调 ───────────────

// ─────────────── XComponent 输入回调 ───────────────

/* kind 编码与 libblender.so 中 Blender_OnPointerEvent 约定一致 */
enum : int {
    PTR_MOUSE_MOVE   = 0,
    PTR_MOUSE_DOWN   = 1,
    PTR_MOUSE_UP     = 2,
    PTR_TOUCH_DOWN   = 10,
    PTR_TOUCH_MOVE   = 11,
    PTR_TOUCH_UP     = 12,
    PTR_TOUCH_CANCEL = 13,
};

static napi_value SendKeyEvent(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);

    int32_t action = 0, keyCode = 0, metaState = 0;
    napi_get_value_int32(env, argv[0], &action);
    napi_get_value_int32(env, argv[1], &keyCode);
    napi_get_value_int32(env, argv[2], &metaState);

    if (g_blender.OnKeyEvent) {
        g_blender.OnKeyEvent(action, keyCode, metaState);
    }
    return nullptr;
}

static napi_value SendKeyEventW(napi_env env, napi_callback_info info)
{
  size_t argc = 4;
  napi_value argv[4];
  napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);

  int32_t window_id = 0, action = 0, keyCode = 0, metaState = 0;
  napi_get_value_int32(env, argv[0], &window_id);
  napi_get_value_int32(env, argv[1], &action);
  napi_get_value_int32(env, argv[2], &keyCode);
  napi_get_value_int32(env, argv[3], &metaState);

  if (g_blender2.OnKeyW) {
    g_blender2.OnKeyW(window_id, action, keyCode, metaState);
  }
  return nullptr;
}

struct XCompRegistry {
  std::mutex m;
  /* comp 指针 → id */
  std::unordered_map<OH_NativeXComponent *, int> comp_to_id;
} g_xreg;

static int xcomp_id_of(OH_NativeXComponent *c)
{
  std::lock_guard<std::mutex> lk(g_xreg.m);
  auto it = g_xreg.comp_to_id.find(c);
  return (it == g_xreg.comp_to_id.end()) ? 0 : it->second;
}
static void xcomp_bind(OH_NativeXComponent *c, int id)
{
  std::lock_guard<std::mutex> lk(g_xreg.m);
  g_xreg.comp_to_id[c] = id;
}
static void xcomp_unbind(OH_NativeXComponent *c)
{
  std::lock_guard<std::mutex> lk(g_xreg.m);
  g_xreg.comp_to_id.erase(c);
}

static void OnAnySurfaceCreated(OH_NativeXComponent *comp, void *window)
{
  uint64_t w = 0, h = 0;
  OH_NativeXComponent_GetXComponentSize(comp, window, &w, &h);
  int id = xcomp_id_of(comp);
  LOGI("[XComp] surfaceCreated id=%{public}d nw=%{public}p %{public}llux%{public}llu",
       id, window, (unsigned long long)w, (unsigned long long)h);

  if (id == 0) {
    /* 主窗口: 走原有渲染线程启动 */
    g_rc.win = (OHNativeWindow *)window;
    g_rc.w = (uint32_t)w; g_rc.h = (uint32_t)h;
    if (!g_blender.handle && !LoadBlenderByOrder()) return;
    g_rc.running = true;
    g_renderThread = std::thread(RenderThreadMain);
  } else {
    /* 子窗口: 回传 surface,唤醒 Blender 主线程 */
    if (g_blender2.OnSubSurfaceReady) {
      g_blender2.OnSubSurfaceReady(id, window, (uint32_t)w, (uint32_t)h);
    }
  }
}

static void OnAnySurfaceChanged(OH_NativeXComponent *comp, void *window)
{
  uint64_t w = 0, h = 0;
  OH_NativeXComponent_GetXComponentSize(comp, window, &w, &h);
  int id = xcomp_id_of(comp);
  if (g_blender2.OnResizeW) g_blender2.OnResizeW(id, (uint32_t)w, (uint32_t)h);
}

static void OnAnySurfaceDestroyed(OH_NativeXComponent *comp, void * /*window*/)
{
  int id = xcomp_id_of(comp);
  LOGI("[XComp] surfaceDestroyed id=%{public}d", id);
  if (id == 0) {
    g_rc.running = false;
    if (g_renderThread.joinable()) g_renderThread.join();
    g_rc.win = nullptr;
  } else {
    if (g_blender2.OnSubClosed) g_blender2.OnSubClosed(id);
  }
  xcomp_unbind(comp);
}

static void DispatchAnyTouch(OH_NativeXComponent *comp, void *window)
{
  if (!g_blender2.OnPointerW) return;
  OH_NativeXComponent_TouchEvent ev{};
  if (OH_NativeXComponent_GetTouchEvent(comp, window, &ev) != 0) return;
  if (ev.id >= 100) return;
  int kind = -1;
  switch (ev.type) {
    case OH_NATIVEXCOMPONENT_DOWN:   kind = 10; break;
    case OH_NATIVEXCOMPONENT_UP:     kind = 12; break;
    case OH_NATIVEXCOMPONENT_MOVE:   kind = 11; break;
    case OH_NATIVEXCOMPONENT_CANCEL: kind = 13; break;
    default: return;
  }
  int id = xcomp_id_of(comp);
  g_blender2.OnPointerW(id, kind, ev.id, ev.x, ev.y);
}

static void OnAnyMouse(OH_NativeXComponent *comp, void *window)
{
  if (!g_blender2.OnPointerW) return;
  OH_NativeXComponent_MouseEvent ev{};
  if (OH_NativeXComponent_GetMouseEvent(comp, window, &ev) != 0) return;
  int btn = 0;
  switch (ev.button) {
    case OH_NATIVEXCOMPONENT_LEFT_BUTTON:   btn = 0; break;
    case OH_NATIVEXCOMPONENT_MIDDLE_BUTTON: btn = 1; break;
    case OH_NATIVEXCOMPONENT_RIGHT_BUTTON:  btn = 2; break;
    default: btn = 0; break;
  }
  int kind = -1;
  switch (ev.action) {
    case OH_NATIVEXCOMPONENT_MOUSE_MOVE:    kind = 0; break;
    case OH_NATIVEXCOMPONENT_MOUSE_PRESS:   kind = 1; break;
    case OH_NATIVEXCOMPONENT_MOUSE_RELEASE: kind = 2; break;
    default: return;
  }
  int id = xcomp_id_of(comp);
  g_blender2.OnPointerW(id, kind, btn, ev.x, ev.y);
}
static void OnAnyHover(OH_NativeXComponent *, bool) {}

static OH_NativeXComponent_Callback g_common_cbk = {
    OnAnySurfaceCreated, OnAnySurfaceChanged,
    OnAnySurfaceDestroyed, DispatchAnyTouch};
static OH_NativeXComponent_MouseEvent_Callback g_common_mouse_cbk = {
    OnAnyMouse, OnAnyHover};

struct SubWinReq {
  enum Kind { kCreate, kDestroy } kind;
  int id;
  int w, h;
  std::string title;
};

static napi_threadsafe_function g_tsfn = nullptr;
/* 由 ArkTS 侧提供的 JS 回调: (kind:number, id:number, w:number, h:number, title:string) */

static void call_js_from_tsfn(napi_env env, napi_value js_cb, void *, void *data)
{
  auto *req = static_cast<SubWinReq *>(data);
  LOGI("[napi] call_js_from_tsfn kind=%{public}d id=%{public}d", req->kind, req->id);
  if (env && js_cb) {
    napi_value undefined, argv[5];
    napi_get_undefined(env, &undefined);
    napi_create_int32(env, req->kind, &argv[0]);
    napi_create_int32(env, req->id,   &argv[1]);
    napi_create_int32(env, req->w,    &argv[2]);
    napi_create_int32(env, req->h,    &argv[3]);
    napi_create_string_utf8(env, req->title.c_str(), NAPI_AUTO_LENGTH, &argv[4]);
    napi_call_function(env, undefined, js_cb, 5, argv, nullptr);
  } else {
    LOGE("[napi] call_js_from_tsfn: env or js_cb is null");
  }
  delete req;
}

/* Blender 主线程会调这两个 hook: */
static void host_request_create(int id, int w, int h, const char *title)
{
  LOGI("[napi] host_request_create id=%{public}d w=%{public}d h=%{public}d title=%{public}s g_tsfn=%{public}p",
       id, w, h, title ? title : "(null)", (void*)g_tsfn);
  if (!g_tsfn) { LOGE("[napi] g_tsfn is NULL, drop request"); return; }
  auto *req = new SubWinReq{SubWinReq::kCreate, id, w, h, title ? title : ""};
  napi_status s = napi_call_threadsafe_function(g_tsfn, req, napi_tsfn_blocking);
  LOGI("[napi] napi_call_threadsafe_function returned %{public}d", (int)s);
}
static void host_request_destroy(int id)
{
  LOGI("[napi] host_request_destroy id=%{public}d g_tsfn=%{public}p",
       id, (void*)g_tsfn);
  if (!g_tsfn) { LOGE("[napi] g_tsfn is NULL, drop destroy"); return; }
  auto *req = new SubWinReq{SubWinReq::kDestroy, id, 0, 0, ""};
  napi_call_threadsafe_function(g_tsfn, req, napi_tsfn_blocking);
}

static void try_install_subwindow_hooks(const char *from)
{
  if (g_hooks_installed.load()) return;
  if (!g_tsfn) {
    LOGI("[napi] try_install_subwindow_hooks(%{public}s): TSFN not ready yet", from);
    return;
  }
  if (!g_rc.inited.load()) {
    LOGI("[napi] try_install_subwindow_hooks(%{public}s): blender not inited yet", from);
    return;
  }
  if (!g_blender2.SetSubWindowHooks) {
    LOGE("[napi] try_install_subwindow_hooks(%{public}s): SetSubWindowHooks symbol missing", from);
    return;
  }
  bool expected = false;
  if (!g_hooks_installed.compare_exchange_strong(expected, true)) return;
  LOGI("[napi] installing SubWindow hooks (from=%{public}s)", from);
  g_blender2.SetSubWindowHooks(host_request_create, host_request_destroy);
}

// ─────────────── NAPI 导出 ───────────────
static napi_value SetDatafilesPath(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value argv[1];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    size_t len = 0;
    napi_get_value_string_utf8(env, argv[0], nullptr, 0, &len);
    static std::string s; s.resize(len);
    napi_get_value_string_utf8(env, argv[0], s.data(), len + 1, &len);
    // s 是 .../files/blender/datafiles
    setenv("BLENDER_SYSTEM_DATAFILES", s.c_str(), 1);
    // scripts 和 datafiles 是平级目录，推导出来
    std::string blender_base = s.substr(0, s.rfind('/'));  // .../files/blender
    std::string scripts_path = blender_base + "/scripts";
    setenv("BLENDER_SYSTEM_SCRIPTS", scripts_path.c_str(), 1);
    LOGI("BLENDER_SYSTEM_DATAFILES = %{public}s", s.c_str());
    LOGI("BLENDER_SYSTEM_SCRIPTS   = %{public}s", scripts_path.c_str());
    return nullptr;
}

static napi_value SetPythonHome(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value argv[1];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    size_t len = 0;
    napi_get_value_string_utf8(env, argv[0], nullptr, 0, &len);
    static std::string home; home.resize(len);
    napi_get_value_string_utf8(env, argv[0], home.data(), len + 1, &len);

    setenv("PYTHONHOME", home.c_str(), 1);
    std::string pypath = home + ":" + home + "/lib-dynload";
    setenv("PYTHONPATH", pypath.c_str(), 1);
    setenv("PYTHONDONTWRITEBYTECODE", "1", 1);
    setenv("PYTHONNOUSERSITE", "1", 1);
    LOGI("PYTHONHOME=%{public}s", home.c_str());
    return nullptr;
}

/* ArkTS 侧调: registerSubWindowCallback(callback: (kind,id,w,h,title)=>void) */
static napi_value RegisterSubWindowCallback(napi_env env, napi_callback_info info)
{
  size_t argc = 1; napi_value argv[1];
  napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);

  napi_value name;
  napi_create_string_utf8(env, "SubWindowTSFn", NAPI_AUTO_LENGTH, &name);
  napi_status s = napi_create_threadsafe_function(env, argv[0], nullptr, name,
                                                  0, 1, nullptr, nullptr, nullptr,
                                                  call_js_from_tsfn, &g_tsfn);
  LOGI("[napi] RegisterSubWindowCallback: napi_create_threadsafe_function=%{public}d g_tsfn=%{public}p",
       (int)s, (void*)g_tsfn);
  napi_unref_threadsafe_function(env, g_tsfn);

  /* 现在告诉 Blender: 我(napi 层)可以处理子窗口请求了 */
  try_install_subwindow_hooks("RegisterSubWindowCallback");
  return nullptr;
}

/* ArkTS 侧在子 XComponent onLoad 时,把它的 xcomponentId 字符串传下来,
 * napi 侧根据 exports 属性拿到 OH_NativeXComponent*,和 blender window id 绑定 */
static napi_value BindSubXComponent(napi_env env, napi_callback_info info)
{
  size_t argc = 2; napi_value argv[2];
  napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);

  /* argv[0] = XComponent 对象(等价于 exports 的 OH_NATIVE_XCOMPONENT_OBJ),
   *          由 ArkTS 端从 XComponent Controller 拿到,通过 module 导出的
   *          方式暴露给 napi.
   * 更简单可靠的做法:让 ArkTS 传 window_id,然后 napi 层利用 module 全局
   *          "最新一次 NapiInit 拿到的 nx"来匹配。
   *
   * 这里演示"通过属性名字符串"的路线: */
  int32_t window_id = 0;
  napi_get_value_int32(env, argv[1], &window_id);

  OH_NativeXComponent *nx = nullptr;
  napi_status st = napi_unwrap(env, argv[0], (void **)&nx);
  if (st != napi_ok || !nx) {
    LOGE("[BindSubXComponent] napi_unwrap failed");
    return nullptr;
  }
  xcomp_bind(nx, window_id);
  OH_NativeXComponent_RegisterCallback(nx, &g_common_cbk);
  OH_NativeXComponent_RegisterMouseEventCallback(nx, &g_common_mouse_cbk);
  LOGI("[BindSubXComponent] bound nx=%{public}p id=%{public}d", (void*)nx, window_id);
  return nullptr;
}

EXTERN_C_START
static napi_value NapiInit(napi_env env, napi_value exports)
{
  napi_property_descriptor desc[] = {
    { "setDatafilesPath",       nullptr, SetDatafilesPath,        nullptr, nullptr, nullptr, napi_default, nullptr },
    { "notifyDatafilesReady",   nullptr, NotifyDatafilesReady,    nullptr, nullptr, nullptr, napi_default, nullptr },
    { "setPythonHome",          nullptr, SetPythonHome,           nullptr, nullptr, nullptr, napi_default, nullptr },
    { "sendKeyEvent",           nullptr, SendKeyEvent,            nullptr, nullptr, nullptr, napi_default, nullptr },
    { "isBlenderReady",         nullptr, IsBlenderReady,          nullptr, nullptr, nullptr, napi_default, nullptr },
    { "registerSubWindowCallback", nullptr, RegisterSubWindowCallback, nullptr, nullptr, nullptr, napi_default, nullptr },
    { "sendKeyEventW",          nullptr, SendKeyEventW,           nullptr, nullptr, nullptr, napi_default, nullptr },
  };
  napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);

  napi_value xcompObj;
  if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &xcompObj) == napi_ok) {
    OH_NativeXComponent *nx = nullptr;
    if (napi_unwrap(env, xcompObj, (void **)&nx) == napi_ok && nx) {
      /* 用 id 字符串识别是主 XComponent 还是子 XComponent */
      char id_buf[128] = {0};
      uint64_t id_len = sizeof(id_buf);
      OH_NativeXComponent_GetXComponentId(nx, id_buf, &id_len);
      int window_id = 0;
      if (strncmp(id_buf, "blender_sub_", 12) == 0) {
        window_id = atoi(id_buf + 12);
      } else {
        window_id = 0;  /* blender_canvas 或其他 -> 主窗口 */
      }
      xcomp_bind(nx, window_id);
      OH_NativeXComponent_RegisterCallback(nx, &g_common_cbk);
      OH_NativeXComponent_RegisterMouseEventCallback(nx, &g_common_mouse_cbk);
      LOGI("[NapiInit] XComponent id=%{public}s -> window_id=%{public}d", id_buf, window_id);
      LOGI("[NapiInit] fired, xcomp id=%{public}s -> window_id=%{public}d", id_buf, window_id);

    }
  }
  return exports;
}
EXTERN_C_END

static napi_module demoModule = {
    .nm_version = 1, .nm_flags = 0, .nm_filename = nullptr,
    .nm_register_func = NapiInit, .nm_modname = "entry",
    .nm_priv = nullptr, .reserved = {0},
};
extern "C" __attribute__((constructor)) void RegisterEntryModule(void) {
    napi_module_register(&demoModule);
}