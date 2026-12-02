// Big Screen: shows a USB capture card on a huge flat or curved screen in VR.
// OpenXR + OpenGL ES. The video is drawn into a swapchain that the runtime composites
// as a quad (flat) or cylinder (curved) layer, which gives the sharpest, lowest-latency result.

#include <android/log.h>
#include <android_native_app_glue.h>
#include <jni.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <mutex>

#include "font.h"
#include "uvc_source.h"

#define LOG_TAG "BigScreen"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#define XR_CHECK(x)                                                   \
    do {                                                              \
        XrResult _r = (x);                                            \
        if (XR_FAILED(_r)) { LOGE("%s failed: %d", #x, (int)_r); }   \
    } while (0)

// ---------------------------------------------------------------- JNI from MainActivity

static std::mutex g_javaTextMutex;
static std::string g_javaText = "starting...";

extern "C" JNIEXPORT void JNICALL
Java_com_t339_bigscreen_MainActivity_nativeSetStatusText(JNIEnv* env, jclass, jstring text) {
    const char* c = env->GetStringUTFChars(text, nullptr);
    std::lock_guard<std::mutex> l(g_javaTextMutex);
    g_javaText = c;
    env->ReleaseStringUTFChars(text, c);
}

extern "C" JNIEXPORT void JNICALL
Java_com_t339_bigscreen_MainActivity_nativeUsbOpened(JNIEnv*, jclass, jint fd, jint vid, jint pid) {
    LOGI("USB device %04x:%04x fd=%d", vid, pid, fd);
    uvcsrc::open(fd);
}

extern "C" JNIEXPORT void JNICALL
Java_com_t339_bigscreen_MainActivity_nativeUsbClosed(JNIEnv*, jclass) {
    LOGI("USB device closed");
    uvcsrc::close();
}

// ---------------------------------------------------------------- small maths

namespace {

const float kPi = 3.14159265358979f;

XrQuaternionf quatMul(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

XrQuaternionf quatAxisAngle(float x, float y, float z, float angle) {
    float s = std::sin(angle * 0.5f);
    return {x * s, y * s, z * s, std::cos(angle * 0.5f)};
}

XrVector3f quatRotate(const XrQuaternionf& q, const XrVector3f& v) {
    // v' = q * v * q^-1
    XrVector3f u{q.x, q.y, q.z};
    float s = q.w;
    float dotUV = u.x * v.x + u.y * v.y + u.z * v.z;
    float dotUU = u.x * u.x + u.y * u.y + u.z * u.z;
    XrVector3f cross{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    return {2.0f * dotUV * u.x + (s * s - dotUU) * v.x + 2.0f * s * cross.x,
            2.0f * dotUV * u.y + (s * s - dotUU) * v.y + 2.0f * s * cross.y,
            2.0f * dotUV * u.z + (s * s - dotUU) * v.z + 2.0f * s * cross.z};
}

float clampf(float v, float lo, float hi) { return std::max(lo, std::min(hi, v)); }

// ---------------------------------------------------------------- settings

struct Settings {
    float distance = 3.0f;   // metres from your head to the middle of the screen
    float width = 4.0f;      // metres, measured along the screen surface
    float curve = 0.5f;      // 0 = flat, 1 = curved round your head
};

std::string g_settingsPath;

void loadSettings(Settings& s) {
    FILE* f = fopen(g_settingsPath.c_str(), "r");
    if (!f) return;
    Settings t;
    if (fscanf(f, "%f %f %f", &t.distance, &t.width, &t.curve) == 3) s = t;
    fclose(f);
}

void saveSettings(const Settings& s) {
    FILE* f = fopen(g_settingsPath.c_str(), "w");
    if (!f) return;
    fprintf(f, "%f %f %f\n", s.distance, s.width, s.curve);
    fclose(f);
}

// ---------------------------------------------------------------- shaders

const char* kVS = R"(#version 300 es
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})";

// The YUY2 frame is uploaded as an RGBA8 texture half the video width:
// each texel holds Y0 U Y1 V for two neighbouring pixels.
const char* kFS = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp sampler2D uTex;
uniform highp sampler2D uY;
uniform highp sampler2D uU;
uniform highp sampler2D uV;
uniform int uPlanar;      // 1 = decoded MJPEG: Y, U, V planes, full-range BT.601
uniform ivec2 uChroma;    // chroma plane size
uniform ivec2 uVideo;
uniform ivec2 uTarget;
uniform int uMode;        // 0 = video, 1 = solid colour, 2 = status text image
uniform highp sampler2D uOverlay;
uniform vec3 uColor;
uniform int uLinearize;   // swapchain is sRGB: output linear values
out vec4 outColor;

vec3 toLinear(vec3 c) {
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
}

void main() {
    vec3 rgb;
    if (uMode == 1) {
        rgb = uColor;
    } else if (uMode == 2) {
        ivec2 p = ivec2(gl_FragCoord.xy);
        rgb = texelFetch(uOverlay, ivec2(p.x, uTarget.y - 1 - p.y), 0).rgb;
    } else {
        ivec2 p = ivec2(gl_FragCoord.xy);
        int vx = p.x * uVideo.x / uTarget.x;
        int vy = (uTarget.y - 1 - p.y) * uVideo.y / uTarget.y;   // video rows go top-down
        if (uPlanar == 1) {
            float y = texelFetch(uY, ivec2(vx, vy), 0).r;
            ivec2 c = ivec2(vx * uChroma.x / uVideo.x, vy * uChroma.y / uVideo.y);
            float u = texelFetch(uU, c, 0).r - 0.5;
            float v = texelFetch(uV, c, 0).r - 0.5;
            rgb = vec3(y + 1.402 * v, y - 0.344136 * u - 0.714136 * v, y + 1.772 * u);
        } else {
            vec4 t = texelFetch(uTex, ivec2(vx >> 1, vy), 0);
            float y = ((vx & 1) == 0) ? t.r : t.b;
            float u = t.g - 0.5;
            float v = t.a - 0.5;
            // HDMI video: BT.709, limited range
            y = (y - 16.0 / 255.0) * (255.0 / 219.0);
            u *= 255.0 / 224.0;
            v *= 255.0 / 224.0;
            rgb = vec3(y + 1.5748 * v, y - 0.1873 * u - 0.4681 * v, y + 1.8556 * u);
        }
        rgb = clamp(rgb, 0.0, 1.0);
    }
    outColor = vec4(uLinearize == 1 ? toLinear(rgb) : rgb, 1.0);
})";

GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        LOGE("shader: %s", log);
    }
    return s;
}

// ---------------------------------------------------------------- app state

struct App {
    android_app* android = nullptr;
    bool resumed = false;

    // EGL
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;

    // OpenXR
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false;
    XrSpace localSpace = XR_NULL_HANDLE;
    XrSpace viewSpace = XR_NULL_HANDLE;
    bool hasCylinder = false;
    bool hasPicoControllers = false;

    XrSwapchain swapchain = XR_NULL_HANDLE;
    int64_t swapFormat = 0;
    int swapW = 1920, swapH = 1080;
    std::vector<XrSwapchainImageOpenGLESKHR> swapImages;
    bool swapHasImage = false;

    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction rightStick = XR_NULL_HANDLE;
    XrAction leftStick = XR_NULL_HANDLE;
    XrAction recenter = XR_NULL_HANDLE;
    XrAction info = XR_NULL_HANDLE;
    bool hasRefreshExt = false;
    float refreshRate = 0;
    std::string refreshRates;
    XrPath rightHand = XR_NULL_PATH, leftHand = XR_NULL_PATH;

    // GL
    GLuint program = 0, fbo = 0, videoTex = 0, vao = 0;
    int texW = 0, texH = 0;
    int videoW = 1920, videoH = 1080;
    uvcsrc::Frame frame;
    bool haveVideo = false, planar = false;
    GLuint planeTex[3] = {0, 0, 0};
    int planeW = 0, planeH = 0, chromaW = 0, chromaH = 0;
    uint64_t frameSeq = 0;
    int drawnStatus = -1;
    GLuint overlayTex = 0;
    std::vector<uint8_t> overlay;
    std::string drawnText;

    // Screen placement
    Settings settings;
    bool anchored = false;
    XrPosef anchor{{0, 0, 0, 1}, {0, 0, 0}};
    bool settingsDirty = false;
    float idleTime = 0;
    bool recenterWasDown = false;
    bool infoWasDown = false;
    bool showInfo = false;
    // measured rates for the info screen
    float statTimer = 0;
    uint64_t statCardFrames = 0;
    int statUploads = 0, statDisplayFrames = 0;
    float cardFps = 0, uploadFps = 0, displayFps = 0;
};

// ---------------------------------------------------------------- EGL

bool initEgl(App& a) {
    a.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(a.display, nullptr, nullptr);
    const EGLint cfgAttr[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                              EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                              EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(a.display, cfgAttr, &a.config, 1, &n) || n == 0) { LOGE("eglChooseConfig"); return false; }
    const EGLint ctxAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    a.context = eglCreateContext(a.display, a.config, EGL_NO_CONTEXT, ctxAttr);
    if (a.context == EGL_NO_CONTEXT) { LOGE("eglCreateContext"); return false; }
    const EGLint pbAttr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    a.surface = eglCreatePbufferSurface(a.display, a.config, pbAttr);
    eglMakeCurrent(a.display, a.surface, a.surface, a.context);
    return true;
}

void initGl(App& a) {
    a.program = glCreateProgram();
    glAttachShader(a.program, compile(GL_VERTEX_SHADER, kVS));
    glAttachShader(a.program, compile(GL_FRAGMENT_SHADER, kFS));
    glLinkProgram(a.program);
    glGenFramebuffers(1, &a.fbo);
    glGenTextures(1, &a.videoTex);
    glGenVertexArrays(1, &a.vao);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

// ---------------------------------------------------------------- OpenXR setup

bool hasExt(const std::vector<XrExtensionProperties>& exts, const char* name) {
    for (auto& e : exts) if (strcmp(e.extensionName, name) == 0) return true;
    return false;
}

bool initXr(App& a) {
    PFN_xrInitializeLoaderKHR initLoader = nullptr;
    xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&initLoader);
    if (initLoader) {
        XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
        li.applicationVM = a.android->activity->vm;
        li.applicationContext = a.android->activity->clazz;
        initLoader((XrLoaderInitInfoBaseHeaderKHR*)&li);
    }

    uint32_t count = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
    std::vector<XrExtensionProperties> exts(count, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, count, &count, exts.data());
    for (auto& e : exts) LOGI("XR ext: %s", e.extensionName);

    std::vector<const char*> enable = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
                                       XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME};
    a.hasCylinder = hasExt(exts, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    if (a.hasCylinder) enable.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    a.hasPicoControllers = hasExt(exts, "XR_BD_controller_interaction");
    a.hasRefreshExt = hasExt(exts, "XR_FB_display_refresh_rate");
    if (a.hasRefreshExt) enable.push_back("XR_FB_display_refresh_rate");
    if (a.hasPicoControllers) enable.push_back("XR_BD_controller_interaction");

    XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    android.applicationVM = a.android->activity->vm;
    android.applicationActivity = a.android->activity->clazz;

    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    ci.next = &android;
    strcpy(ci.applicationInfo.applicationName, "Big Screen");
    ci.applicationInfo.applicationVersion = 1;
    strcpy(ci.applicationInfo.engineName, "none");
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    ci.enabledExtensionCount = (uint32_t)enable.size();
    ci.enabledExtensionNames = enable.data();
    XrResult r = xrCreateInstance(&ci, &a.instance);
    if (XR_FAILED(r)) { LOGE("xrCreateInstance failed %d", (int)r); return false; }

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    r = xrGetSystem(a.instance, &sgi, &a.system);
    if (XR_FAILED(r)) { LOGE("xrGetSystem failed %d", (int)r); return false; }

    PFN_xrGetOpenGLESGraphicsRequirementsKHR getReq = nullptr;
    xrGetInstanceProcAddr(a.instance, "xrGetOpenGLESGraphicsRequirementsKHR", (PFN_xrVoidFunction*)&getReq);
    XrGraphicsRequirementsOpenGLESKHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    if (getReq) getReq(a.instance, a.system, &req);

    if (!initEgl(a)) return false;
    initGl(a);

    XrGraphicsBindingOpenGLESAndroidKHR gb{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
    gb.display = a.display;
    gb.config = a.config;
    gb.context = a.context;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &gb;
    sci.systemId = a.system;
    r = xrCreateSession(a.instance, &sci, &a.session);
    if (XR_FAILED(r)) { LOGE("xrCreateSession failed %d", (int)r); return false; }

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace.orientation.w = 1;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    XR_CHECK(xrCreateReferenceSpace(a.session, &rs, &a.localSpace));
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    XR_CHECK(xrCreateReferenceSpace(a.session, &rs, &a.viewSpace));

    // Swapchain: prefer sRGB so colours are handled correctly by the compositor.
    uint32_t fc = 0;
    xrEnumerateSwapchainFormats(a.session, 0, &fc, nullptr);
    std::vector<int64_t> formats(fc);
    xrEnumerateSwapchainFormats(a.session, fc, &fc, formats.data());
    a.swapFormat = GL_RGBA8;
    for (int64_t f : formats) if (f == GL_SRGB8_ALPHA8) a.swapFormat = GL_SRGB8_ALPHA8;

    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sc.format = a.swapFormat;
    sc.sampleCount = 1;
    sc.width = a.swapW;
    sc.height = a.swapH;
    sc.faceCount = 1;
    sc.arraySize = 1;
    sc.mipCount = 1;
    r = xrCreateSwapchain(a.session, &sc, &a.swapchain);
    if (XR_FAILED(r)) { LOGE("xrCreateSwapchain failed %d", (int)r); return false; }
    uint32_t ic = 0;
    xrEnumerateSwapchainImages(a.swapchain, 0, &ic, nullptr);
    a.swapImages.assign(ic, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(a.swapchain, ic, &ic, (XrSwapchainImageBaseHeader*)a.swapImages.data());

    glGenTextures(1, &a.overlayTex);
    glBindTexture(GL_TEXTURE_2D, a.overlayTex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, a.swapW, a.swapH);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    // Controls
    xrStringToPath(a.instance, "/user/hand/right", &a.rightHand);
    xrStringToPath(a.instance, "/user/hand/left", &a.leftHand);
    XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(asci.actionSetName, "screen");
    strcpy(asci.localizedActionSetName, "Screen");
    XR_CHECK(xrCreateActionSet(a.instance, &asci, &a.actionSet));

    auto makeAction = [&](XrAction& out, const char* name, XrActionType type) {
        XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO};
        aci.actionType = type;
        strcpy(aci.actionName, name);
        strcpy(aci.localizedActionName, name);
        XR_CHECK(xrCreateAction(a.actionSet, &aci, &out));
    };
    makeAction(a.rightStick, "right_stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
    makeAction(a.leftStick, "left_stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
    makeAction(a.recenter, "recenter", XR_ACTION_TYPE_BOOLEAN_INPUT);
    makeAction(a.info, "info", XR_ACTION_TYPE_BOOLEAN_INPUT);

    auto path = [&](const char* s) { XrPath p; xrStringToPath(a.instance, s, &p); return p; };
    auto suggest = [&](const char* profile, std::vector<XrActionSuggestedBinding> b) {
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = path(profile);
        sb.suggestedBindings = b.data();
        sb.countSuggestedBindings = (uint32_t)b.size();
        XrResult res = xrSuggestInteractionProfileBindings(a.instance, &sb);
        LOGI("bindings for %s: %d", profile, (int)res);
    };
    std::vector<XrActionSuggestedBinding> full = {
        {a.rightStick, path("/user/hand/right/input/thumbstick")},
        {a.leftStick, path("/user/hand/left/input/thumbstick")},
        {a.recenter, path("/user/hand/right/input/a/click")},
        {a.recenter, path("/user/hand/left/input/x/click")},
        {a.info, path("/user/hand/right/input/b/click")},
        {a.info, path("/user/hand/left/input/y/click")},
    };
    if (a.hasPicoControllers) suggest("/interaction_profiles/bytedance/pico_neo3_controller", full);
    suggest("/interaction_profiles/oculus/touch_controller", full);
    suggest("/interaction_profiles/khr/simple_controller",
            {{a.recenter, path("/user/hand/right/input/select/click")}});

    XrSessionActionSetsAttachInfo att{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    att.countActionSets = 1;
    att.actionSets = &a.actionSet;
    XR_CHECK(xrAttachSessionActionSets(a.session, &att));

    // 60 fps video looks smoothest at a refresh rate that's a multiple of 60 (120 Hz); otherwise the highest.
    if (a.hasRefreshExt) {
        PFN_xrEnumerateDisplayRefreshRatesFB enumRates = nullptr;
        PFN_xrRequestDisplayRefreshRateFB requestRate = nullptr;
        xrGetInstanceProcAddr(a.instance, "xrEnumerateDisplayRefreshRatesFB", (PFN_xrVoidFunction*)&enumRates);
        xrGetInstanceProcAddr(a.instance, "xrRequestDisplayRefreshRateFB", (PFN_xrVoidFunction*)&requestRate);
        if (enumRates && requestRate) {
            uint32_t n = 0;
            enumRates(a.session, 0, &n, nullptr);
            std::vector<float> rates(n);
            enumRates(a.session, n, &n, rates.data());
            float best = 0, best60 = 0;
            for (float r : rates) {
                char buf[16];
                snprintf(buf, sizeof buf, "%.0f ", r);
                a.refreshRates += buf;
                best = std::max(best, r);
                if (std::fabs(std::fmod(r, 60.0f)) < 0.5f) best60 = std::max(best60, r);
            }
            float want = best60 > 0 ? best60 : best;
            if (want > 0 && XR_SUCCEEDED(requestRate(a.session, want))) a.refreshRate = want;
        }
    }

    LOGI("OpenXR ready. cylinder=%d pico_controllers=%d format=0x%llx", a.hasCylinder, a.hasPicoControllers,
         (long long)a.swapFormat);
    return true;
}

// ---------------------------------------------------------------- per-frame

// Puts the screen straight ahead of where you're looking (keeps pitch so it works lying down, drops roll).
void doRecenter(App& a, XrTime t) {
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(a.viewSpace, a.localSpace, t, &loc))) return;
    if (!(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) return;
    XrVector3f fwd = quatRotate(loc.pose.orientation, {0, 0, -1});
    float yaw = std::atan2(-fwd.x, -fwd.z);
    float pitch = std::asin(clampf(fwd.y, -1.f, 1.f));
    a.anchor.orientation = quatMul(quatAxisAngle(0, 1, 0, yaw), quatAxisAngle(1, 0, 0, pitch));
    a.anchor.position = (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ? loc.pose.position
                                                                                     : XrVector3f{0, 0, 0};
    a.anchored = true;
}

float deadzone(float v) {
    const float dz = 0.25f;
    if (std::fabs(v) < dz) return 0;
    return (v - std::copysign(dz, v)) / (1 - dz);
}

void handleInput(App& a, XrTime t, float dt) {
    XrActiveActionSet active{a.actionSet, XR_NULL_PATH};
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = 1;
    sync.activeActionSets = &active;
    if (XR_FAILED(xrSyncActions(a.session, &sync))) return;

    auto vec2 = [&](XrAction act) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = act;
        XrActionStateVector2f s{XR_TYPE_ACTION_STATE_VECTOR2F};
        xrGetActionStateVector2f(a.session, &gi, &s);
        return s.isActive ? s.currentState : XrVector2f{0, 0};
    };
    XrVector2f r = vec2(a.rightStick);
    XrVector2f l = vec2(a.leftStick);

    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a.recenter;
    XrActionStateBoolean b{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(a.session, &gi, &b);
    bool down = b.isActive && b.currentState;
    if (down && !a.recenterWasDown) doRecenter(a, t);
    a.recenterWasDown = down;

    gi.action = a.info;
    XrActionStateBoolean ib{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(a.session, &gi, &ib);
    bool idown = ib.isActive && ib.currentState;
    if (idown && !a.infoWasDown) a.showInfo = !a.showInfo;
    a.infoWasDown = idown;

    float ry = deadzone(r.y), rx = deadzone(r.x), ly = deadzone(l.y);
    Settings& s = a.settings;
    if (ry != 0 || rx != 0 || ly != 0) {
        s.distance = clampf(s.distance * std::exp(ry * dt * 0.8f), 0.8f, 30.0f);   // push away / pull closer
        s.width = clampf(s.width * std::exp(rx * dt * 0.8f), 0.5f, 60.0f);         // bigger / smaller
        s.curve = clampf(s.curve + ly * dt * 0.5f, 0.0f, 1.0f);                     // more / less curve
        a.settingsDirty = true;
        a.idleTime = 0;
    } else if (a.settingsDirty) {
        a.idleTime += dt;
        if (a.idleTime > 1.0f) { saveSettings(s); a.settingsDirty = false; }
    }
}

// Software-renders the status screen (background + wrapped text) into a.overlay (RGBA, top-down).
void renderStatusImage(App& a, const std::string& text, const uint8_t bg[3]) {
    const int W = a.swapW, H = a.swapH, scale = 2, margin = 80;
    const int cw = kGlyphW * scale, ch = kGlyphH * scale;
    const int cols = (W - 2 * margin) / cw;
    a.overlay.resize((size_t)W * H * 4);
    for (size_t i = 0; i < a.overlay.size(); i += 4) {
        a.overlay[i] = bg[0]; a.overlay[i + 1] = bg[1]; a.overlay[i + 2] = bg[2]; a.overlay[i + 3] = 255;
    }
    int col = 0, row = 0;
    auto newline = [&] { col = 0; row++; };
    for (char c : text) {
        if (c == '\n') { newline(); continue; }
        if (col >= cols) newline();
        int y0 = margin + row * ch, x0 = margin + col * cw;
        if (y0 + ch > H - margin) break;
        if (c >= 32 && c < 127) {
            const uint16_t* g = kFont[c - 32];
            for (int gy = 0; gy < kGlyphH; gy++) {
                for (int gx = 0; gx < kGlyphW; gx++) {
                    if (!((g[gy] >> (15 - gx)) & 1)) continue;
                    for (int sy = 0; sy < scale; sy++)
                        for (int sx = 0; sx < scale; sx++) {
                            size_t o = ((size_t)(y0 + gy * scale + sy) * W + (x0 + gx * scale + sx)) * 4;
                            a.overlay[o] = a.overlay[o + 1] = a.overlay[o + 2] = 235;
                        }
                }
            }
        }
        col++;
    }
    glBindTexture(GL_TEXTURE_2D, a.overlayTex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, a.overlay.data());
}

const char* statusName(int st) {
    switch (st) {
        case 0: return "waiting for capture card";
        case 1: return "opening card";
        case 2: return "streaming";
        case 3: return "card has no usable video mode";
        default: return "card error";
    }
}

// Draws the newest video frame (or a status colour) into the swapchain if anything changed.
void updateSwapchain(App& a) {
    int st = (int)uvcsrc::status();
    bool newFrame = false;
    if (st == (int)uvcsrc::Status::Streaming) {
        newFrame = uvcsrc::latestFrame(a.frameSeq, a.frame);
        if (newFrame) {
            const uvcsrc::Frame& f = a.frame;
            int w = f.width, h = f.height;
            a.videoW = w;
            a.videoH = h;
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            if (f.format == uvcsrc::Format::YUY2) {
                glBindTexture(GL_TEXTURE_2D, a.videoTex);
                if (a.texW != w / 2 || a.texH != h) {
                    glDeleteTextures(1, &a.videoTex);
                    glGenTextures(1, &a.videoTex);
                    glBindTexture(GL_TEXTURE_2D, a.videoTex);
                    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w / 2, h);
                    a.texW = w / 2;
                    a.texH = h;
                }
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w / 2, h, GL_RGBA, GL_UNSIGNED_BYTE, f.data.data());
                a.planar = false;
            } else {
                if (a.planeW != w || a.planeH != h || a.chromaW != f.chromaW || a.chromaH != f.chromaH) {
                    glDeleteTextures(3, a.planeTex);
                    glGenTextures(3, a.planeTex);
                    for (int i = 0; i < 3; i++) {
                        glBindTexture(GL_TEXTURE_2D, a.planeTex[i]);
                        glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, i == 0 ? w : f.chromaW, i == 0 ? h : f.chromaH);
                    }
                    a.planeW = w; a.planeH = h; a.chromaW = f.chromaW; a.chromaH = f.chromaH;
                }
                size_t ySize = (size_t)w * h, cSize = (size_t)f.chromaW * f.chromaH;
                glBindTexture(GL_TEXTURE_2D, a.planeTex[0]);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_UNSIGNED_BYTE, f.data.data());
                glBindTexture(GL_TEXTURE_2D, a.planeTex[1]);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f.chromaW, f.chromaH, GL_RED, GL_UNSIGNED_BYTE, f.data.data() + ySize);
                glBindTexture(GL_TEXTURE_2D, a.planeTex[2]);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f.chromaW, f.chromaH, GL_RED, GL_UNSIGNED_BYTE,
                                f.data.data() + ySize + cSize);
                a.planar = true;
            }
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            a.haveVideo = true;
            a.statUploads++;
        }
    }
    bool showVideo = st == (int)uvcsrc::Status::Streaming && a.haveVideo && !a.showInfo;
    std::string text;
    if (!showVideo) {
        std::string javaText;
        { std::lock_guard<std::mutex> l(g_javaTextMutex); javaText = g_javaText; }
        char stats[320];
        snprintf(stats, sizeof stats,
                 "\nFrames from card: %.1f/s   shown: %.1f/s   decode: %.1f ms\nHeadset: %.1f fps, refresh %s (available: %s)",
                 a.cardFps, a.uploadFps, uvcsrc::decodeMs(), a.displayFps,
                 a.refreshRate > 0 ? (std::to_string((int)a.refreshRate) + " Hz").c_str() : "default",
                 a.refreshRates.empty() ? "unknown" : a.refreshRates.c_str());
        text = "BIG SCREEN\n\n" + javaText + "\nVideo: " + statusName(st) + "\n  " + uvcsrc::lastMessage() + stats +
               "\n\nA / X = recenter   B / Y = this info on/off\nright stick = distance & size   left stick = curve";
    }
    if (!newFrame && a.swapHasImage && (showVideo || (st == a.drawnStatus && text == a.drawnText))) return;

    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(a.swapchain, &ai, &idx))) return;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(a.swapchain, &wi);

    glBindFramebuffer(GL_FRAMEBUFFER, a.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, a.swapImages[idx].image, 0);
    glViewport(0, 0, a.swapW, a.swapH);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glUseProgram(a.program);
    glBindVertexArray(a.vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, a.videoTex);
    glUniform1i(glGetUniformLocation(a.program, "uTex"), 0);
    glUniform2i(glGetUniformLocation(a.program, "uVideo"), a.videoW, a.videoH);
    glUniform2i(glGetUniformLocation(a.program, "uTarget"), a.swapW, a.swapH);
    glUniform1i(glGetUniformLocation(a.program, "uLinearize"), a.swapFormat == GL_SRGB8_ALPHA8 ? 1 : 0);

    if (!showVideo) {
        // Status colours: dark blue = no card, grey = card found / waiting for video, dark red = problem.
        uint8_t bg[3] = {10, 16, 40};
        if (st == (int)uvcsrc::Status::NoFormat || st == (int)uvcsrc::Status::Failed) { bg[0] = 70; bg[1] = 8; bg[2] = 8; }
        else if (st == (int)uvcsrc::Status::Opening || st == (int)uvcsrc::Status::Streaming) { bg[0] = bg[1] = bg[2] = 30; }
        renderStatusImage(a, text, bg);
        glBindFramebuffer(GL_FRAMEBUFFER, a.fbo);
        glUseProgram(a.program);
        glBindVertexArray(a.vao);
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, a.overlayTex);
    glUniform1i(glGetUniformLocation(a.program, "uOverlay"), 1);
    const char* planeNames[3] = {"uY", "uU", "uV"};
    for (int i = 0; i < 3; i++) {
        glActiveTexture(GL_TEXTURE2 + i);
        glBindTexture(GL_TEXTURE_2D, a.planeTex[i]);
        glUniform1i(glGetUniformLocation(a.program, planeNames[i]), 2 + i);
    }
    glUniform1i(glGetUniformLocation(a.program, "uPlanar"), a.planar ? 1 : 0);
    glUniform2i(glGetUniformLocation(a.program, "uChroma"), a.chromaW, a.chromaH);
    glActiveTexture(GL_TEXTURE0);
    glUniform1i(glGetUniformLocation(a.program, "uMode"), showVideo ? 0 : 2);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(a.swapchain, &ri);
    a.swapHasImage = true;
    a.drawnStatus = st;
    a.drawnText = text;
}

void renderFrame(App& a, float dt) {
    XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(a.session, &fwi, &fs))) return;
    XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
    xrBeginFrame(a.session, &fbi);

    if (a.state == XR_SESSION_STATE_FOCUSED) handleInput(a, fs.predictedDisplayTime, dt);
    if (!a.anchored) doRecenter(a, fs.predictedDisplayTime);

    a.statDisplayFrames++;
    a.statTimer += dt;
    if (a.statTimer >= 1.0f) {
        uint64_t cf = uvcsrc::framesReceived();
        a.cardFps = (cf - a.statCardFrames) / a.statTimer;
        a.uploadFps = a.statUploads / a.statTimer;
        a.displayFps = a.statDisplayFrames / a.statTimer;
        a.statCardFrames = cf;
        a.statUploads = 0;
        a.statDisplayFrames = 0;
        a.statTimer = 0;
    }

    updateSwapchain(a);

    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerCylinderKHR cyl{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    const XrCompositionLayerBaseHeader* layers[1];
    uint32_t layerCount = 0;

    if (fs.shouldRender && a.swapHasImage && a.anchored) {
        const Settings& s = a.settings;
        float aspect = (float)a.videoW / (float)a.videoH;
        XrSwapchainSubImage sub{};
        sub.swapchain = a.swapchain;
        sub.imageRect = {{0, 0}, {a.swapW, a.swapH}};

        // curve = 0..1 maps to radius = distance / curve: at 1 the cylinder is centred on your head.
        float radius = s.curve > 0.02f ? s.distance / s.curve : 0;
        float angle = radius > 0 ? s.width / radius : 0;
        bool curved = a.hasCylinder && radius > 0 && angle > 0.01f;

        if (curved) {
            angle = std::min(angle, 2 * kPi * 0.98f);
            cyl.space = a.localSpace;
            cyl.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            cyl.subImage = sub;
            cyl.pose.orientation = a.anchor.orientation;
            XrVector3f off = quatRotate(a.anchor.orientation, {0, 0, -(s.distance - radius)});
            cyl.pose.position = {a.anchor.position.x + off.x, a.anchor.position.y + off.y,
                                 a.anchor.position.z + off.z};
            cyl.radius = radius;
            cyl.centralAngle = angle;
            cyl.aspectRatio = aspect;
            layers[layerCount++] = (XrCompositionLayerBaseHeader*)&cyl;
        } else {
            quad.space = a.localSpace;
            quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            quad.subImage = sub;
            quad.pose.orientation = a.anchor.orientation;
            XrVector3f off = quatRotate(a.anchor.orientation, {0, 0, -s.distance});
            quad.pose.position = {a.anchor.position.x + off.x, a.anchor.position.y + off.y,
                                  a.anchor.position.z + off.z};
            quad.size = {s.width, s.width / aspect};
            layers[layerCount++] = (XrCompositionLayerBaseHeader*)&quad;
        }
    }

    XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
    fei.displayTime = fs.predictedDisplayTime;
    fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fei.layerCount = layerCount;
    fei.layers = layers;
    XR_CHECK(xrEndFrame(a.session, &fei));
}

void pollXrEvents(App& a) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(a.instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* sc = (XrEventDataSessionStateChanged*)&ev;
            a.state = sc->state;
            LOGI("session state %d", (int)a.state);
            if (a.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                XR_CHECK(xrBeginSession(a.session, &bi));
                a.running = true;
            } else if (a.state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(a.session);
                a.running = false;
            } else if (a.state == XR_SESSION_STATE_EXITING || a.state == XR_SESSION_STATE_LOSS_PENDING) {
                a.running = false;
                ANativeActivity_finish(a.android->activity);
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            a.anchored = false;   // user recentred with the system button: follow it
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

void onAppCmd(android_app* app, int32_t cmd) {
    App& a = *(App*)app->userData;
    if (cmd == APP_CMD_RESUME) a.resumed = true;
    if (cmd == APP_CMD_PAUSE) a.resumed = false;
}

}  // namespace

void android_main(android_app* app) {
    App a;
    a.android = app;
    app->userData = &a;
    app->onAppCmd = onAppCmd;
    g_settingsPath = std::string(app->activity->internalDataPath) + "/screen.txt";
    loadSettings(a.settings);

    if (!initXr(a)) {
        LOGE("OpenXR init failed");
        ANativeActivity_finish(app->activity);
    }

    auto last = std::chrono::steady_clock::now();
    while (!app->destroyRequested) {
        int events;
        android_poll_source* source;
        int timeout = a.running ? 0 : 100;
        while (ALooper_pollOnce(timeout, nullptr, &events, (void**)&source) >= 0) {
            if (source) source->process(app, source);
            if (app->destroyRequested) break;
            timeout = 0;
        }
        if (!a.session) continue;
        pollXrEvents(a);
        if (!a.running) continue;

        auto now = std::chrono::steady_clock::now();
        float dt = std::min(0.1f, std::chrono::duration<float>(now - last).count());
        last = now;
        renderFrame(a, dt);
    }

    if (a.settingsDirty) saveSettings(a.settings);
    if (a.swapchain) xrDestroySwapchain(a.swapchain);
    if (a.session) xrDestroySession(a.session);
    if (a.instance) xrDestroyInstance(a.instance);
    if (a.display != EGL_NO_DISPLAY) {
        eglMakeCurrent(a.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (a.context != EGL_NO_CONTEXT) eglDestroyContext(a.display, a.context);
        if (a.surface != EGL_NO_SURFACE) eglDestroySurface(a.display, a.surface);
        eglTerminate(a.display);
    }
}
