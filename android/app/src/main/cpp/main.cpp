// Big Screen: shows a USB capture card on a huge flat or curved screen in VR.
// OpenXR + OpenGL ES. The video is drawn into a swapchain that the runtime composites
// as a quad (flat) or cylinder (curved) layer, which gives the sharpest, lowest-latency result.
// Extra layers: optional passthrough (bottom), ambient glow behind the screen, and a menu panel.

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

#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <cstdlib>
#include <deque>
#include <vector>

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

// ---------------------------------------------------------------- AI 3D depth worker (DepthWorker.java)

static const int kDepthSize = 256;
static const int kRefinedW = 640, kRefinedH = 360;   // edge-aware depth and the eye-shift maps (a third of the video size)
static std::atomic<bool> g_depthWanted{false};
static std::mutex g_smallMutex;
static std::vector<uint8_t> g_small(kDepthSize * kDepthSize * 3);
static bool g_smallNew = false;
static std::mutex g_depthMutex;
static std::vector<float> g_depth(kDepthSize * kDepthSize, 0.5f);
static uint64_t g_depthSeq = 0;
static float g_depthMs = 0;
static std::string g_depthInfo = "not started";
static int g_depthCount = 0;
// The small picture each depth map was made from: guides the edge-aware upscaling of the depth.
static std::vector<uint8_t> g_workerGuide(kDepthSize * kDepthSize * 3);   // worker thread only
static std::vector<uint8_t> g_guide(kDepthSize * kDepthSize * 3);         // under g_depthMutex

extern "C" JNIEXPORT jboolean JNICALL
Java_com_t339_bigscreen_DepthWorker_nativeDepthWanted(JNIEnv*, jclass) {
    return g_depthWanted.load() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_t339_bigscreen_DepthWorker_nativeGetSmallFrame(JNIEnv* env, jclass, jbyteArray rgb) {
    std::lock_guard<std::mutex> l(g_smallMutex);
    if (!g_smallNew) return JNI_FALSE;
    env->SetByteArrayRegion(rgb, 0, (jsize)g_small.size(), (const jbyte*)g_small.data());
    g_workerGuide = g_small;
    g_smallNew = false;
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_t339_bigscreen_DepthWorker_nativeSetDepth(JNIEnv* env, jclass, jfloatArray depth, jfloat ms, jstring info) {
    std::lock_guard<std::mutex> l(g_depthMutex);
    if (info) {
        const char* c = env->GetStringUTFChars(info, nullptr);
        g_depthInfo = c;
        env->ReleaseStringUTFChars(info, c);
    }
    if (!depth) return;
    env->GetFloatArrayRegion(depth, 0, (jsize)g_depth.size(), g_depth.data());
    g_guide = g_workerGuide;
    g_depthMs = g_depthMs * 0.9f + ms * 0.1f;
    g_depthSeq++;
    g_depthCount++;
}

// Lists the phone's NNAPI accelerators ("name|type", type 2 = CPU, 3 = GPU, 4 = accelerator) so the depth
// worker can try each one by name. Uses dlopen so the app still starts if NNAPI is missing.
extern "C" JNIEXPORT jobjectArray JNICALL
Java_com_t339_bigscreen_DepthWorker_nativeNnapiDevices(JNIEnv* env, jclass) {
    std::vector<std::string> out;
    if (void* lib = dlopen("libneuralnetworks.so", RTLD_NOW)) {
        auto count = (int (*)(uint32_t*))dlsym(lib, "ANeuralNetworks_getDeviceCount");
        auto get = (int (*)(uint32_t, void**))dlsym(lib, "ANeuralNetworks_getDevice");
        auto name = (int (*)(const void*, const char**))dlsym(lib, "ANeuralNetworksDevice_getName");
        auto type = (int (*)(const void*, int32_t*))dlsym(lib, "ANeuralNetworksDevice_getType");
        uint32_t n = 0;
        if (count && get && name && type && count(&n) == 0) {
            for (uint32_t i = 0; i < n; i++) {
                void* d = nullptr;
                const char* nm = nullptr;
                int32_t t = 0;
                if (get(i, &d) == 0 && name(d, &nm) == 0 && nm) {
                    type(d, &t);
                    out.push_back(std::string(nm) + "|" + std::to_string(t));
                }
            }
        }
    }
    jobjectArray arr = env->NewObjectArray((jsize)out.size(), env->FindClass("java/lang/String"), nullptr);
    for (size_t i = 0; i < out.size(); i++) {
        jstring s = env->NewStringUTF(out[i].c_str());
        env->SetObjectArrayElement(arr, (jsize)i, s);
        env->DeleteLocalRef(s);
    }
    return arr;
}

// ---------------------------------------------------------------- phone cast (NetCast.java)

static std::mutex g_netMutex;
static uvcsrc::Frame g_netScratch;
static uint64_t g_netSeq = 0;
// Smoothing buffer: decoded phone frames wait here and are shown at the same spacing the phone made them,
// a little later than they arrive, so Wi-Fi hiccups don't turn into jerky motion.
struct NetQueued { uvcsrc::Frame f; int64_t showUs; };
static std::deque<NetQueued> g_netQueue;
static std::vector<uvcsrc::Frame> g_netPool;          // spare buffers, to avoid reallocating
static int64_t g_netOffsetUs = INT64_MIN;             // arrival time minus phone time, best case seen
static float g_netDelayMs = 50;                       // how far behind the best case frames are shown
static int g_netLate = 0;                             // frames that missed their slot (for the info screen)
static std::atomic<int64_t> g_netLastMs{0};
static std::atomic<bool> g_netConnected{false};
static std::string g_netStatus = "off";
static int g_netCount = 0;

static int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

extern "C" JNIEXPORT void JNICALL
Java_com_t339_bigscreen_NetCast_nativeNetFrame(JNIEnv* env, jclass, jobject yb, jobject ub, jobject vb, jint w, jint h,
                                              jint yStride, jint uvStride, jint uvPix, jlong ptsUs) {
    const uint8_t* Y = (const uint8_t*)env->GetDirectBufferAddress(yb);
    const uint8_t* U = (const uint8_t*)env->GetDirectBufferAddress(ub);
    const uint8_t* V = (const uint8_t*)env->GetDirectBufferAddress(vb);
    if (!Y || !U || !V || w < 16 || h < 16) return;
    w &= ~1; h &= ~1;
    {
        std::lock_guard<std::mutex> l(g_netMutex);
        if (!g_netPool.empty()) { g_netScratch = std::move(g_netPool.back()); g_netPool.pop_back(); }
    }
    uvcsrc::Frame& f = g_netScratch;   // only the decode thread writes here
    f.format = uvcsrc::Format::Planar;
    f.limited = true;
    f.width = w; f.height = h; f.chromaW = w / 2; f.chromaH = h / 2;
    size_t ySize = (size_t)w * h, cSize = (size_t)f.chromaW * f.chromaH;
    f.data.resize(ySize + 2 * cSize);
    for (int r = 0; r < h; r++) memcpy(&f.data[(size_t)r * w], Y + (size_t)r * yStride, w);
    uint8_t* du = &f.data[ySize];
    uint8_t* dv = &f.data[ySize + cSize];
    for (int r = 0; r < f.chromaH; r++) {
        const uint8_t* su = U + (size_t)r * uvStride;
        const uint8_t* sv = V + (size_t)r * uvStride;
        uint8_t* ou = du + (size_t)r * f.chromaW;
        uint8_t* ov = dv + (size_t)r * f.chromaW;
        if (uvPix == 1) { memcpy(ou, su, f.chromaW); memcpy(ov, sv, f.chromaW); }
        else for (int x = 0; x < f.chromaW; x++) { ou[x] = su[x * uvPix]; ov[x] = sv[x * uvPix]; }
    }
    int64_t arriveUs = std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now().time_since_epoch()).count();
    std::lock_guard<std::mutex> l(g_netMutex);
    // Track the clock offset (the fastest a frame has ever got here), letting it creep up slowly so a
    // drifting phone clock is followed; then how late this frame is compared with that best case.
    int64_t off = arriveUs - (int64_t)ptsUs;
    if (g_netOffsetUs == INT64_MIN || off < g_netOffsetUs || std::abs((long long)(off - g_netOffsetUs)) > 2000000) g_netOffsetUs = off;
    else g_netOffsetUs += 20;
    float lateMs = (off - g_netOffsetUs) / 1000.0f;
    // Buffer just enough to cover recent lateness (grows at once, shrinks slowly), between 20 and 250 ms.
    g_netDelayMs = std::max(g_netDelayMs * 0.998f, lateMs + 8.0f);
    g_netDelayMs = std::min(250.0f, std::max(20.0f, g_netDelayMs));
    g_netQueue.push_back({std::move(g_netScratch), (int64_t)ptsUs});
    g_netScratch = uvcsrc::Frame();
    while (g_netQueue.size() > 16) { g_netPool.push_back(std::move(g_netQueue.front().f)); g_netQueue.pop_front(); }
    g_netSeq++;
    g_netCount++;
    g_netLastMs = nowMs();
}

extern "C" JNIEXPORT void JNICALL
Java_com_t339_bigscreen_NetCast_nativeNetStatus(JNIEnv* env, jclass, jstring text, jboolean connected) {
    const char* c = env->GetStringUTFChars(text, nullptr);
    std::lock_guard<std::mutex> l(g_netMutex);
    g_netStatus = c;
    env->ReleaseStringUTFChars(text, c);
    g_netConnected = connected != JNI_FALSE;
}

extern "C" JNIEXPORT jfloat JNICALL
Java_com_t339_bigscreen_NetCast_nativeNetDelayMs(JNIEnv*, jclass) {
    std::lock_guard<std::mutex> l(g_netMutex);
    return g_netDelayMs;
}

// The phone counts as the video source while it's connected and sent a picture in the last 1.5 s.
static bool netActive() { return g_netConnected.load() && nowMs() - g_netLastMs.load() < 1500; }

// Hands over the newest frame whose time has come (phone time + offset + buffer), dropping any older ones.
static bool netLatest(uint64_t& lastSeq, uvcsrc::Frame& out) {
    int64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::lock_guard<std::mutex> l(g_netMutex);
    int64_t cutoff = nowUs - g_netOffsetUs - (int64_t)(g_netDelayMs * 1000);   // in phone time
    int pick = -1;
    for (int i = 0; i < (int)g_netQueue.size(); i++) if (g_netQueue[i].showUs <= cutoff) pick = i;
    if (pick < 0) return false;
    if (pick > 0) g_netLate += pick;   // skipped frames: their slot passed before they were shown
    for (int i = 0; i < pick; i++) { g_netPool.push_back(std::move(g_netQueue.front().f)); g_netQueue.pop_front(); }
    if (!out.data.empty()) g_netPool.push_back(std::move(out));
    out = std::move(g_netQueue.front().f);
    g_netQueue.pop_front();
    while (g_netPool.size() > 4) g_netPool.pop_back();
    lastSeq = ++g_netSeq;
    return true;
}

namespace {

// ---------------------------------------------------------------- small maths

const float kPi = 3.14159265358979f;

XrQuaternionf quatMul(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
XrQuaternionf quatConj(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }
XrQuaternionf quatAxisAngle(float x, float y, float z, float angle) {
    float s = std::sin(angle * 0.5f);
    return {x * s, y * s, z * s, std::cos(angle * 0.5f)};
}
XrVector3f quatRotate(const XrQuaternionf& q, const XrVector3f& v) {
    XrVector3f u{q.x, q.y, q.z};
    float s = q.w;
    float dotUV = u.x * v.x + u.y * v.y + u.z * v.z;
    float dotUU = u.x * u.x + u.y * u.y + u.z * u.z;
    XrVector3f c{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    return {2.0f * dotUV * u.x + (s * s - dotUU) * v.x + 2.0f * s * c.x,
            2.0f * dotUV * u.y + (s * s - dotUU) * v.y + 2.0f * s * c.y,
            2.0f * dotUV * u.z + (s * s - dotUU) * v.z + 2.0f * s * c.z};
}
XrVector3f add(const XrVector3f& a, const XrVector3f& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrVector3f sub(const XrVector3f& a, const XrVector3f& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
// a * b (apply b in a's frame)
XrPosef poseMul(const XrPosef& a, const XrPosef& b) {
    return {quatMul(a.orientation, b.orientation), add(a.position, quatRotate(a.orientation, b.position))};
}
XrPosef poseInv(const XrPosef& p) {
    XrQuaternionf ci = quatConj(p.orientation);
    XrVector3f t = quatRotate(ci, p.position);
    return {ci, {-t.x, -t.y, -t.z}};
}
float clampf(float v, float lo, float hi) { return std::max(lo, std::min(hi, v)); }

// Keeps yaw and pitch of an orientation, drops roll (screens stay level).
XrQuaternionf levelled(const XrQuaternionf& q) {
    XrVector3f fwd = quatRotate(q, {0, 0, -1});
    float yaw = std::atan2(-fwd.x, -fwd.z);
    float pitch = std::asin(clampf(fwd.y, -1.f, 1.f));
    return quatMul(quatAxisAngle(0, 1, 0, yaw), quatAxisAngle(1, 0, 0, pitch));
}

// ---------------------------------------------------------------- settings

struct ScreenShape {
    float distance = 3.0f;  // metres from your head to the middle of the screen
    float width = 4.0f;     // metres, measured along the screen surface
    float curve = 0.5f;     // 0 = flat, 1 = curved round your head
};

// Everything about how the picture looks; game presets and the three saved profiles are Looks.
struct Look {
    ScreenShape shape;
    int glow = 2;          // 0 off, 1 low, 2 medium, 3 high
    int mode3d = 0;        // 0 2D, 1 side-by-side, 2 top-bottom, 3 AI 3D
    int swapEyes = 0;
    int sharpen = 0;       // 0 off, 1 low, 2 high
    int scanlines = 0;     // 0 off, 1 on
    int rotate = 0;        // 0 none, 1 = 90 degrees, 2 = 270 degrees (vertical "TATE" games)
    int aiStrength = 1;    // 0 low, 1 medium, 2 high
    int aiPlace = 1;       // AI 3D: 0 into the screen, 1 balanced, 2 pop out
};

struct Settings : Look {
    int passthrough = 0;   // 0 off, 1 on
    int refresh = 0;       // 0 auto, 1 = 120 Hz, 2 = 90 Hz, 3 = 72 Hz
    int cropBars = 1;      // 1 = cut off black bars (letterboxed films) automatically
    Look profiles[3];
    bool profSet[3] = {false, false, false};
};

std::string g_settingsPath;

void writeLook(FILE* f, const Look& l) {
    fprintf(f, "%f %f %f %d %d %d %d %d %d %d %d\n", l.shape.distance, l.shape.width, l.shape.curve, l.glow, l.mode3d,
            l.swapEyes, l.sharpen, l.scanlines, l.rotate, l.aiStrength, l.aiPlace);
}
bool readLook(FILE* f, Look& l, bool v4) {
    if (fscanf(f, "%f %f %f %d %d %d %d %d %d %d", &l.shape.distance, &l.shape.width, &l.shape.curve, &l.glow,
               &l.mode3d, &l.swapEyes, &l.sharpen, &l.scanlines, &l.rotate, &l.aiStrength) != 10) return false;
    return !v4 || fscanf(f, "%d", &l.aiPlace) == 1;
}
void sanitize(Look& l) {
    l.glow = std::max(0, std::min(3, l.glow));
    l.mode3d = std::max(0, std::min(3, l.mode3d));
    l.sharpen = std::max(0, std::min(2, l.sharpen));
    l.rotate = std::max(0, std::min(2, l.rotate));
    l.aiStrength = std::max(0, std::min(2, l.aiStrength));
    l.aiPlace = std::max(0, std::min(2, l.aiPlace));
}

void saveSettings(const Settings& s) {
    FILE* f = fopen(g_settingsPath.c_str(), "w");
    if (!f) return;
    fprintf(f, "v6 %d %d %d\n", s.passthrough, s.refresh, s.cropBars);
    writeLook(f, s);
    for (int i = 0; i < 3; i++) {
        fprintf(f, "%d ", s.profSet[i] ? 1 : 0);
        writeLook(f, s.profiles[i]);
    }
    fclose(f);
}

void loadSettings(Settings& s) {
    FILE* f = fopen(g_settingsPath.c_str(), "r");
    if (!f) return;
    char ver[8] = {0};
    Settings t;
    bool v4 = false, v5 = false, v6 = false;
    if (fscanf(f, "%7s", ver) == 1 &&
        ((v6 = strcmp(ver, "v6") == 0) || (v5 = strcmp(ver, "v5") == 0) || (v4 = strcmp(ver, "v4") == 0) ||
         strcmp(ver, "v3") == 0) &&
        fscanf(f, "%d", &t.passthrough) == 1 && (!(v5 || v6) || fscanf(f, "%d", &t.refresh) == 1) &&
        (!v6 || fscanf(f, "%d", &t.cropBars) == 1) && readLook(f, t, v4 || v5 || v6)) {
        v4 = v4 || v5 || v6;
        t.cropBars = t.cropBars ? 1 : 0;
        t.refresh = std::max(0, std::min(3, t.refresh));
        for (int i = 0; i < 3; i++) {
            int set = 0;
            if (fscanf(f, "%d", &set) == 1 && readLook(f, t.profiles[i], v4)) t.profSet[i] = set != 0;
        }
        sanitize(t);
        for (auto& p : t.profiles) sanitize(p);
        s = t;
    } else {
        // older files start with the screen shape
        rewind(f);
        if (strcmp(ver, "v2") == 0) fscanf(f, "%7s", ver);
        if (fscanf(f, "%f %f %f", &t.shape.distance, &t.shape.width, &t.shape.curve) == 3) s.shape = t.shape;
    }
    fclose(f);
}

// ---------------------------------------------------------------- shaders

const char* kVS = R"(#version 300 es
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})";

// YUY2 frames are uploaded as RGBA8 at half width (Y0 U Y1 V per texel).
// MJPEG frames arrive decoded as three 8-bit planes (Y, U, V).
const char* kFS = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp sampler2D uTex;
uniform highp sampler2D uY;
uniform highp sampler2D uU;
uniform highp sampler2D uV;
uniform highp sampler2D uOverlay;
uniform int uPlanar;      // 1 = planes: decoded MJPEG (full-range BT.601) or phone cast (uLimited)
uniform int uLimited;     // planes are limited-range BT.709 (phone cast)
uniform vec2 uFit;        // share of the screen the picture fills (unused: the screen takes the picture's shape)
uniform vec4 uCrop;       // part of the picture to show (x0, y0, x1, y1): black bars cut off
uniform ivec2 uChroma;
uniform ivec2 uVideo;
uniform ivec2 uTarget;
uniform int uMode;        // 0 = video, 2 = status text image
uniform int uLinearize;   // swapchain is sRGB: output linear values
uniform float uSharpen;   // 0 = off
uniform float uScanlines; // 0 = off, else strength
uniform highp sampler2D uDepth;  // AI 3D: 256x256 depth map from the model, 0 = far .. 1 = near
uniform sampler2D uGuide;        // AI 3D: the 256x256 picture that depth map was made from
uniform sampler2D uRefined;      // AI 3D: depth upscaled to follow the real picture's edges (uMode 3 makes it)
uniform float uDepthAmount;      // AI 3D: shift per unit of depth, as a fraction of the width (0 = off)
uniform float uConv;             // AI 3D: depth that sits on the screen; nearer pops out, further goes in
uniform sampler2D uOffsets;      // AI 3D: per-eye sideways shift (R = left eye, G = right), made by uMode 4
uniform float uMaxShift;         // AI 3D: largest shift either way (uOffsets 0..1 maps to -max..+max)
uniform float uEye;              // -1 left eye, +1 right eye
uniform int uOffsetX;            // x offset of this eye's half in the render target
out vec4 outColor;

vec3 toLinear(vec3 c) {
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
}

vec3 videoRGB(int vx, int vy) {
    vx = clamp(vx, 0, uVideo.x - 1);
    vy = clamp(vy, 0, uVideo.y - 1);
    if (uPlanar == 1) {
        float y = texelFetch(uY, ivec2(vx, vy), 0).r;
        ivec2 c = ivec2(vx * uChroma.x / uVideo.x, vy * uChroma.y / uVideo.y);
        float u = texelFetch(uU, c, 0).r - 0.5;
        float v = texelFetch(uV, c, 0).r - 0.5;
        if (uLimited == 1) {
            y = (y - 16.0 / 255.0) * (255.0 / 219.0);
            u *= 255.0 / 224.0;
            v *= 255.0 / 224.0;
            return vec3(y + 1.5748 * v, y - 0.1873 * u - 0.4681 * v, y + 1.8556 * u);
        }
        return vec3(y + 1.402 * v, y - 0.344136 * u - 0.714136 * v, y + 1.772 * u);
    }
    vec4 t = texelFetch(uTex, ivec2(vx >> 1, vy), 0);
    float y = ((vx & 1) == 0) ? t.r : t.b;
    float u = (t.g - 0.5) * (255.0 / 224.0);
    float v = (t.a - 0.5) * (255.0 / 224.0);
    y = (y - 16.0 / 255.0) * (255.0 / 219.0);   // HDMI video: BT.709, limited range
    return vec3(y + 1.5748 * v, y - 0.1873 * u - 0.4681 * v, y + 1.8556 * u);
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec3 rgb;
    if (uMode == 2) {
        rgb = texelFetch(uOverlay, ivec2(p.x, uTarget.y - 1 - p.y), 0).rgb;
    } else if (uMode == 3) {
        // Edge-aware ("joint bilateral") upscaling of the depth map: each pixel takes the depth of nearby
        // map cells whose colour matches its own, so depth edges snap to the real edges in the picture.
        // Rows here run top-down, like the depth map.
        vec2 uv = (vec2(p) + 0.5) / vec2(uTarget);
        vec3 c = videoRGB(int(uv.x * float(uVideo.x)), int(uv.y * float(uVideo.y)));
        vec2 g = uv * 256.0 - 0.5;
        vec2 g0 = floor(g);
        float sum = 0.0, wsum = 0.0;
        for (int j = -1; j <= 2; j++) {
            for (int i = -1; i <= 2; i++) {
                ivec2 q = clamp(ivec2(g0) + ivec2(i, j), ivec2(0), ivec2(255));
                float d = texelFetch(uDepth, q, 0).r;
                vec3 gc = texelFetch(uGuide, q, 0).rgb;
                vec2 dd = g - vec2(q);
                vec3 dc = c - gc;
                float w = exp(-dot(dd, dd) * 0.5) * (exp(-dot(dc, dc) * 60.0) + 0.002);
                sum += d * w;
                wsum += w;
            }
        }
        outColor = vec4(sum / max(wsum, 1e-6), 0.0, 0.0, 1.0);
        return;
    } else if (uMode == 4) {
        // For each eye, find which part of the picture should appear at this spot. Several things can land
        // on the same spot (an edge of the character and the background behind it): the nearest one wins,
        // so the character's outline isn't doubled or torn.
        vec2 uv = (vec2(p) + 0.5) / vec2(uTarget);
        vec2 res = vec2(0.5);
        const int N = 14;
        float stepW = 2.0 * uMaxShift / float(N - 1);
        for (int e = 0; e < 2; e++) {
            float eye = e == 0 ? -1.0 : 1.0;
            float best = 0.0, bestD = -1.0, bestErr = 1e9, fallback = 0.0;
            for (int k = 0; k < N; k++) {
                float cand = -uMaxShift + stepW * float(k);   // candidate: source = here + cand
                float d = texture(uRefined, vec2(uv.x + cand, uv.y)).r;
                float err = abs(cand - eye * (d - uConv) * uDepthAmount);   // that source is shown here if err ~ 0
                if (err < stepW * 0.75) {
                    if (d > bestD) { bestD = d; best = cand; }
                } else if (err < bestErr) { bestErr = err; fallback = cand; }
            }
            if (bestD < 0.0) best = fallback;
            best = eye * (texture(uRefined, vec2(uv.x + best, uv.y)).r - uConv) * uDepthAmount;   // polish
            res[e] = clamp(best / uMaxShift * 0.5 + 0.5, 0.0, 1.0);
        }
        outColor = vec4(res, 0.0, 1.0);
        return;
    } else {
        int px = p.x - uOffsetX;
        // Screen position (top-down), squeezed to keep the picture's own shape; black outside it.
        vec2 t = (vec2(float(px), float(uTarget.y - 1 - p.y)) + 0.5) / vec2(uTarget);
        t = (t - 0.5) / uFit + 0.5;
        t = mix(uCrop.xy, uCrop.zw, t);
        if (t.x < 0.0 || t.x >= 1.0 || t.y < 0.0 || t.y >= 1.0) {
            outColor = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        int vx = int(t.x * float(uVideo.x));
        int vy = int(t.y * float(uVideo.y));   // video rows go top-down
        if (uDepthAmount > 0.0) {
            // Each eye sees the picture shifted sideways by depth. Look up the depth where the shifted pixel
            // comes FROM (a few refining steps), so edges move cleanly instead of tearing or doubling.
            float x = (float(vx) + 0.5) / float(uVideo.x);
            float y = (float(vy) + 0.5) / float(uVideo.y);
            vec2 o = texture(uOffsets, vec2(x, y)).rg;
            float s = ((uEye < 0.0 ? o.r : o.g) * 2.0 - 1.0) * uMaxShift;
            vx = int(floor((x + s) * float(uVideo.x)));
        }
        rgb = videoRGB(vx, vy);
        if (uSharpen > 0.0) {
            vec3 n = videoRGB(vx, vy - 1) + videoRGB(vx, vy + 1) + videoRGB(vx - 1, vy) + videoRGB(vx + 1, vy);
            rgb += uSharpen * (4.0 * rgb - n);
        }
        if (uScanlines > 0.0) {
            // ~240-line retro scanlines
            float line = float(vy) * 240.0 / float(uVideo.y);
            float w = 0.5 - 0.5 * cos(line * 6.2831853);
            rgb *= 1.0 - uScanlines * w;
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

struct Swapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    int w = 0, h = 0;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    bool hasImage = false;
};

struct Hand {
    XrAction grab = XR_NULL_HANDLE;
    XrAction pose = XR_NULL_HANDLE;
    XrSpace space = XR_NULL_HANDLE;
    bool grabbing = false;
    XrPosef grabOffset{{0, 0, 0, 1}, {0, 0, 0}};
};

enum MenuItem {
    M_GAME, M_SHAPE, M_ROTATE, M_GLOW, M_PASSTHROUGH, M_3D, M_AI, M_AIPLACE, M_SWAP, M_SHARPEN, M_SCANLINES, M_REFRESH, M_CROP,
    M_LOAD1, M_LOAD2, M_LOAD3, M_SAVE1, M_SAVE2, M_SAVE3, M_INFO, M_CLOSE, M_COUNT
};

struct App {
    android_app* android = nullptr;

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
    bool hasCylinder = false, hasPicoControllers = false, hasRefreshExt = false, hasPassthroughExt = false;
    float refreshRate = 0;
    std::string refreshRates, bindingInfo, refreshNote;
    std::vector<float> rates;
    PFN_xrRequestDisplayRefreshRateFB requestRate = nullptr;
    int slowSeconds = 0;
    float autoRate = 0;        // what Auto starts at (120 Hz for 60 fps video)
    float crop[4] = {0, 0, 1, 1};   // shown part of the picture (x0, y0, x1, y1, top-down), black bars cut off
    float cropCand[4] = {0, 0, 1, 1};
    int cropCount = 0, cropCheck = 0, lastCropW = 0, lastCropH = 0;
    float ceiling = 0;         // Auto: highest rate the headset has managed without dropping frames (0 = untested)
    float matchWant = 0;       // Auto: rate that suits the picture's own frame rate, and for how many seconds
    int matchCount = 0;
    int64_t graceUntil = 0;    // don't judge dropped frames before this (start-up, AI 3D engine test)
    int64_t swapFormat = 0;

    Swapchain screen, stereoSc, glowSc, menuSc;   // stereoSc: AI 3D, left eye | right eye

    // Passthrough (XR_FB_passthrough)
    XrPassthroughFB passthrough = XR_NULL_HANDLE;
    XrPassthroughLayerFB passthroughLayer = XR_NULL_HANDLE;
    bool passthroughOk = false, passthroughRunning = false;
    PFN_xrPassthroughStartFB ptStart = nullptr;
    PFN_xrPassthroughPauseFB ptPause = nullptr;
    PFN_xrPassthroughLayerResumeFB ptLayerResume = nullptr;
    PFN_xrPassthroughLayerPauseFB ptLayerPause = nullptr;

    // Controls
    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction rightStick = XR_NULL_HANDLE, leftStick = XR_NULL_HANDLE;
    XrAction buttonA = XR_NULL_HANDLE;   // A / X: recenter, or select in the menu
    XrAction buttonB = XR_NULL_HANDLE;   // B / Y: open / close the menu
    Hand hands[2];                       // 0 left, 1 right
    bool aWasDown = false, bWasDown = false;
    float menuRepeat = 0;
    int menuStickDir = 0;

    // GL
    GLuint program = 0, fbo = 0, videoTex = 0, vao = 0, overlayTex = 0, depthTex = 0, guideTex = 0, refinedTex = 0,
           offsetsTex = 0;
    uint64_t depthSeq = 0;
    bool depthReady = false, stereoShown = false;
    int depthStatCount = 0;
    float depthFps = 0;
    GLuint planeTex[3] = {0, 0, 0};
    int texW = 0, texH = 0;
    int planeW = 0, planeH = 0, chromaW = 0, chromaH = 0;
    int videoW = 1920, videoH = 1080;
    bool haveVideo = false, planar = false;
    uvcsrc::Frame frame;
    uint64_t frameSeq = 0, netSeq = 0;
    bool planarLimited = false;
    float netFps = 0;
    int netStatCount = 0;
    int drawnStatus = -1;
    std::string drawnText;
    std::vector<uint8_t> overlay;
    bool screenDirty = true;   // settings that change the screen image (sharpen, scanlines)

    // Glow: average colours of the picture (sRGB 0..1), updated from frames
    static const int kAvgW = 32, kAvgH = 18;
    float avg[kAvgH][kAvgW][3] = {};
    bool avgValid = false, glowFresh = false;
    int glowCounter = 0;
    std::vector<uint8_t> glowPixels;

    // Menu
    bool menuOpen = false;
    int menuSel = 0;
    XrPosef menuPose{{0, 0, 0, 1}, {0, 0, -1}};
    bool menuDirty = true;
    bool showInfo = false;
    std::string toast;
    float toastTime = 0;

    // Screen placement
    Settings settings;
    bool anchored = false;
    XrPosef anchor{{0, 0, 0, 1}, {0, 0, 0}};
    bool settingsDirty = false;
    float idleTime = 0;

    // Stats
    float statTimer = 0;
    uint64_t statCardFrames = 0;
    int statUploads = 0, statDisplayFrames = 0;
    float cardFps = 0, uploadFps = 0, displayFps = 0;
};

const char* kGlowNames[] = {"Off", "Low", "Medium", "High"};
const float kGlowStrength[] = {0.0f, 0.35f, 0.6f, 0.9f};
const char* k3dNames[] = {"2D", "Side-by-side 3D", "Top-bottom 3D", "AI 3D (experimental)"};
const char* kAiNames[] = {"Low", "Medium", "High"};
// How far behind the screen the far background sits, as a share of the gap between your eyes (1 = infinitely far).
const float kAiFar[] = {0.35f, 0.6f, 0.85f};
const char* kAiPlaceNames[] = {"Into the screen", "Balanced", "Pop out"};
const float kAiPlaceConv[] = {0.95f, 0.75f, 0.5f};   // depth (0 far .. 1 near) that sits exactly on the screen
const char* kRotateNames[] = {"None", "90 degrees (vertical)", "270 degrees (vertical)"};

struct GamePreset { const char* name; Look look; };
Look makeLook(ScreenShape sh, int glow, int sharpen, int scan, int rotate) {
    Look l;
    l.shape = sh; l.glow = glow; l.sharpen = sharpen; l.scanlines = scan; l.rotate = rotate;
    return l;
}
const GamePreset kGames[] = {
    {"Shooter - vertical (TATE)", makeLook({2.4f, 2.6f, 0.0f}, 2, 0, 1, 1)},
    {"Shooter - vertical, other way", makeLook({2.4f, 2.6f, 0.0f}, 2, 0, 1, 2)},
    {"Retro arcade", makeLook({2.8f, 3.6f, 0.35f}, 2, 1, 1, 0)},
    {"Film night", makeLook({4.5f, 9.0f, 0.75f}, 1, 0, 0, 0)},
    {"Racing / action", makeLook({2.4f, 6.0f, 1.0f}, 3, 1, 0, 0)},
    {"Sharp desktop", makeLook({1.6f, 1.9f, 0.0f}, 0, 1, 0, 0)},
};
const int kGameCount = 6;
const char* kSharpenNames[] = {"Off", "Low", "High"};
const float kSharpenAmount[] = {0.0f, 0.12f, 0.3f};

struct Preset { const char* name; ScreenShape shape; };
const Preset kPresets[] = {
    {"Flat TV", {2.5f, 2.6f, 0.0f}},
    {"Gentle curve", {3.0f, 4.0f, 0.45f}},
    {"Wraparound", {2.2f, 6.5f, 1.0f}},
    {"IMAX", {9.0f, 22.0f, 0.6f}},
};
const int kPresetCount = 4;

// ---------------------------------------------------------------- EGL / GL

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

// ---------------------------------------------------------------- text rendering (CPU)

// Draws wrapped text into an RGBA (sRGB) buffer, top-down. Rows listed in `highlightRow` get a bar.
// bgAlpha < 255 makes a see-through panel (premultiplied alpha): the text then gets a dark outline so it
// stays readable over any picture.
void drawText(std::vector<uint8_t>& buf, int W, int H, const std::string& text, const uint8_t bg[3], int scale,
              int margin, int highlightRow = -1, int bgAlpha = 255) {
    buf.resize((size_t)W * H * 4);
    for (size_t i = 0; i < buf.size(); i += 4) {
        buf[i] = bg[0] * bgAlpha / 255; buf[i + 1] = bg[1] * bgAlpha / 255; buf[i + 2] = bg[2] * bgAlpha / 255;
        buf[i + 3] = bgAlpha;
    }
    const bool outline = bgAlpha < 255;
    const int cw = kGlyphW * scale, ch = kGlyphH * scale;
    const int cols = std::max(1, (W - 2 * margin) / cw);
    if (highlightRow >= 0) {
        int y0 = margin + highlightRow * ch;
        for (int y = y0; y < std::min(H, y0 + ch); y++)
            for (int x = margin / 2; x < W - margin / 2; x++) {
                size_t o = ((size_t)y * W + x) * 4;
                int al = outline ? 170 : 255;   // the selection bar stays visible, a little see-through
                buf[o] = 40 * al / 255; buf[o + 1] = 90 * al / 255; buf[o + 2] = 170 * al / 255; buf[o + 3] = al;
            }
    }
    int col = 0, row = 0;
    for (char c : text) {
        if (c == '\n') { col = 0; row++; continue; }
        if (col >= cols) { col = 0; row++; }
        int y0 = margin + row * ch, x0 = margin + col * cw;
        if (y0 + ch > H) break;
        if (c > 32 && c < 127) {
            const uint16_t* g = kFont[c - 32];
            for (int gy = 0; gy < kGlyphH; gy++)
                for (int gx = 0; gx < kGlyphW; gx++) {
                    if (!((g[gy] >> (15 - gx)) & 1)) continue;
                    if (outline) {
                        // dark edge around each lit pixel, unless that spot is part of the letter itself
                        for (int dy = -scale; dy < 2 * scale; dy++)
                            for (int dx = -scale; dx < 2 * scale; dx++) {
                                int px = x0 + gx * scale + dx, py = y0 + gy * scale + dy;
                                if (px < 0 || py < 0 || px >= W || py >= H) continue;
                                size_t o = ((size_t)py * W + px) * 4;
                                if (buf[o] == 235 && buf[o + 3] == 255) continue;
                                buf[o] = buf[o] / 4; buf[o + 1] = buf[o + 1] / 4; buf[o + 2] = buf[o + 2] / 4;
                                buf[o + 3] = std::max<int>(buf[o + 3], 230);
                            }
                    }
                    for (int sy = 0; sy < scale; sy++)
                        for (int sx = 0; sx < scale; sx++) {
                            size_t o = ((size_t)(y0 + gy * scale + sy) * W + (x0 + gx * scale + sx)) * 4;
                            buf[o] = buf[o + 1] = buf[o + 2] = 235;
                            buf[o + 3] = 255;
                        }
                }
        }
        col++;
    }
}

int countRows(const std::string& text, int cols) {
    int rows = 1, col = 0;
    for (char c : text) {
        if (c == '\n') { rows++; col = 0; continue; }
        if (col >= cols) { rows++; col = 0; }
        col++;
    }
    return rows;
}

// ---------------------------------------------------------------- OpenXR setup

bool hasExt(const std::vector<XrExtensionProperties>& exts, const char* name) {
    for (auto& e : exts) if (strcmp(e.extensionName, name) == 0) return true;
    return false;
}

bool makeSwapchain(App& a, Swapchain& sc, int w, int h) {
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = a.swapFormat;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XrResult r = xrCreateSwapchain(a.session, &ci, &sc.handle);
    if (XR_FAILED(r)) { LOGE("xrCreateSwapchain %dx%d failed %d", w, h, (int)r); return false; }
    sc.w = w;
    sc.h = h;
    uint32_t n = 0;
    xrEnumerateSwapchainImages(sc.handle, 0, &n, nullptr);
    sc.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(sc.handle, n, &n, (XrSwapchainImageBaseHeader*)sc.images.data());
    return true;
}

// Uploads an sRGB RGBA buffer (top-down rows) straight into the next swapchain image.
void uploadToSwapchain(Swapchain& sc, const std::vector<uint8_t>& rgba) {
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(sc.handle, &ai, &idx))) return;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(sc.handle, &wi);
    glBindTexture(GL_TEXTURE_2D, sc.images[idx].image);
    // GL images are bottom-up: upload rows in reverse.
    for (int y = 0; y < sc.h; y++)
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, sc.h - 1 - y, sc.w, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                        rgba.data() + (size_t)y * sc.w * 4);
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(sc.handle, &ri);
    sc.hasImage = true;
}

void initPassthrough(App& a) {
    if (!a.hasPassthroughExt) return;
    PFN_xrCreatePassthroughFB create = nullptr;
    PFN_xrCreatePassthroughLayerFB createLayer = nullptr;
    xrGetInstanceProcAddr(a.instance, "xrCreatePassthroughFB", (PFN_xrVoidFunction*)&create);
    xrGetInstanceProcAddr(a.instance, "xrCreatePassthroughLayerFB", (PFN_xrVoidFunction*)&createLayer);
    xrGetInstanceProcAddr(a.instance, "xrPassthroughStartFB", (PFN_xrVoidFunction*)&a.ptStart);
    xrGetInstanceProcAddr(a.instance, "xrPassthroughPauseFB", (PFN_xrVoidFunction*)&a.ptPause);
    xrGetInstanceProcAddr(a.instance, "xrPassthroughLayerResumeFB", (PFN_xrVoidFunction*)&a.ptLayerResume);
    xrGetInstanceProcAddr(a.instance, "xrPassthroughLayerPauseFB", (PFN_xrVoidFunction*)&a.ptLayerPause);
    if (!create || !createLayer || !a.ptStart || !a.ptPause || !a.ptLayerResume || !a.ptLayerPause) return;
    XrPassthroughCreateInfoFB pci{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
    if (XR_FAILED(create(a.session, &pci, &a.passthrough))) return;
    XrPassthroughLayerCreateInfoFB lci{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
    lci.passthrough = a.passthrough;
    lci.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
    if (XR_FAILED(createLayer(a.session, &lci, &a.passthroughLayer))) return;
    a.passthroughOk = true;
}

void setPassthrough(App& a, bool on) {
    if (!a.passthroughOk || on == a.passthroughRunning) return;
    if (on) {
        a.ptStart(a.passthrough);
        a.ptLayerResume(a.passthroughLayer);
    } else {
        a.ptLayerPause(a.passthroughLayer);
        a.ptPause(a.passthrough);
    }
    a.passthroughRunning = on;
}

const char* kRefreshNames[] = {"Auto", "120 Hz", "90 Hz", "72 Hz"};
const float kRefreshHz[] = {0, 120, 90, 72};

// Asks the headset for the chosen refresh rate (Auto = best for 60 fps video, stepping down if frames drop).
void applyRefresh(App& a) {
    a.slowSeconds = 0;
    a.refreshNote.clear();
    a.graceUntil = nowMs() + 20000;
    a.ceiling = 0;
    a.matchWant = 0;
    a.matchCount = 0;
    if (!a.requestRate || a.rates.empty()) return;
    float want = a.settings.refresh == 0 ? a.autoRate : kRefreshHz[a.settings.refresh];
    float pick = 0;
    for (float r : a.rates) if (pick == 0 || std::fabs(r - want) < std::fabs(pick - want)) pick = r;
    if (pick > 0 && XR_SUCCEEDED(a.requestRate(a.session, pick))) a.refreshRate = pick;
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
    auto opt = [&](bool& flag, const char* name) {
        flag = hasExt(exts, name);
        if (flag) enable.push_back(name);
    };
    opt(a.hasCylinder, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    opt(a.hasPicoControllers, "XR_BD_controller_interaction");
    opt(a.hasRefreshExt, "XR_FB_display_refresh_rate");
    opt(a.hasPassthroughExt, XR_FB_PASSTHROUGH_EXTENSION_NAME);

    XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    android.applicationVM = a.android->activity->vm;
    android.applicationActivity = a.android->activity->clazz;

    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    ci.next = &android;
    strcpy(ci.applicationInfo.applicationName, "Big Screen");
    ci.applicationInfo.applicationVersion = 2;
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

    // Swapchains: prefer sRGB so colours are handled correctly by the compositor.
    uint32_t fc = 0;
    xrEnumerateSwapchainFormats(a.session, 0, &fc, nullptr);
    std::vector<int64_t> formats(fc);
    xrEnumerateSwapchainFormats(a.session, fc, &fc, formats.data());
    a.swapFormat = GL_RGBA8;
    for (int64_t f : formats) if (f == GL_SRGB8_ALPHA8) a.swapFormat = GL_SRGB8_ALPHA8;
    if (!makeSwapchain(a, a.screen, 1920, 1080)) return false;
    makeSwapchain(a, a.stereoSc, 3840, 1080);
    makeSwapchain(a, a.glowSc, 96, 54);
    makeSwapchain(a, a.menuSc, 1024, 912);

    glGenTextures(1, &a.depthTex);
    glBindTexture(GL_TEXTURE_2D, a.depthTex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R16F, kDepthSize, kDepthSize);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenTextures(1, &a.guideTex);
    glBindTexture(GL_TEXTURE_2D, a.guideTex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGB8, kDepthSize, kDepthSize);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    glGenTextures(1, &a.refinedTex);
    glBindTexture(GL_TEXTURE_2D, a.refinedTex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, kRefinedW, kRefinedH);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenTextures(1, &a.offsetsTex);
    glBindTexture(GL_TEXTURE_2D, a.offsetsTex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RG8, kRefinedW, kRefinedH);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenTextures(1, &a.overlayTex);
    glBindTexture(GL_TEXTURE_2D, a.overlayTex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, a.screen.w, a.screen.h);

    // Controls
    XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(asci.actionSetName, "screen");
    strcpy(asci.localizedActionSetName, "Screen");
    XR_CHECK(xrCreateActionSet(a.instance, &asci, &a.actionSet));

    auto path = [&](const char* s) { XrPath p = XR_NULL_PATH; xrStringToPath(a.instance, s, &p); return p; };
    auto makeAction = [&](XrAction& out, const char* name, XrActionType type) {
        XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO};
        aci.actionType = type;
        strcpy(aci.actionName, name);
        strcpy(aci.localizedActionName, name);
        XR_CHECK(xrCreateAction(a.actionSet, &aci, &out));
    };
    makeAction(a.rightStick, "right_stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
    makeAction(a.leftStick, "left_stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
    makeAction(a.buttonA, "button_a", XR_ACTION_TYPE_BOOLEAN_INPUT);
    makeAction(a.buttonB, "button_b", XR_ACTION_TYPE_BOOLEAN_INPUT);
    makeAction(a.hands[0].grab, "grab_left", XR_ACTION_TYPE_FLOAT_INPUT);
    makeAction(a.hands[1].grab, "grab_right", XR_ACTION_TYPE_FLOAT_INPUT);
    makeAction(a.hands[0].pose, "pose_left", XR_ACTION_TYPE_POSE_INPUT);
    makeAction(a.hands[1].pose, "pose_right", XR_ACTION_TYPE_POSE_INPUT);

    auto suggest = [&](const char* profile, const char* label, std::vector<XrActionSuggestedBinding> b) {
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = path(profile);
        sb.suggestedBindings = b.data();
        sb.countSuggestedBindings = (uint32_t)b.size();
        XrResult res = xrSuggestInteractionProfileBindings(a.instance, &sb);
        a.bindingInfo += std::string(label) + (XR_SUCCEEDED(res) ? "=ok " : "=fail(" + std::to_string(res) + ") ");
    };
    std::vector<XrActionSuggestedBinding> full = {
        {a.rightStick, path("/user/hand/right/input/thumbstick")},
        {a.leftStick, path("/user/hand/left/input/thumbstick")},
        {a.buttonA, path("/user/hand/right/input/a/click")},
        {a.buttonA, path("/user/hand/left/input/x/click")},
        {a.buttonB, path("/user/hand/right/input/b/click")},
        {a.buttonB, path("/user/hand/left/input/y/click")},
        {a.hands[0].grab, path("/user/hand/left/input/squeeze/value")},
        {a.hands[1].grab, path("/user/hand/right/input/squeeze/value")},
        {a.hands[0].pose, path("/user/hand/left/input/aim/pose")},
        {a.hands[1].pose, path("/user/hand/right/input/aim/pose")},
    };
    if (a.hasPicoControllers) suggest("/interaction_profiles/bytedance/pico_neo3_controller", "neo3", full);
    suggest("/interaction_profiles/oculus/touch_controller", "touch", full);
    suggest("/interaction_profiles/khr/simple_controller", "simple",
            {{a.buttonA, path("/user/hand/right/input/select/click")},
             {a.buttonB, path("/user/hand/left/input/menu/click")},
             {a.hands[0].pose, path("/user/hand/left/input/aim/pose")},
             {a.hands[1].pose, path("/user/hand/right/input/aim/pose")}});

    for (Hand& h : a.hands) {
        XrActionSpaceCreateInfo asci2{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        asci2.action = h.pose;
        asci2.poseInActionSpace.orientation.w = 1;
        XR_CHECK(xrCreateActionSpace(a.session, &asci2, &h.space));
    }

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
            for (float rr : rates) {
                char buf[16];
                snprintf(buf, sizeof buf, "%.0f ", rr);
                a.refreshRates += buf;
                best = std::max(best, rr);
                if (std::fabs(std::fmod(rr, 60.0f)) < 0.5f) best60 = std::max(best60, rr);
            }
            a.autoRate = best60 > 0 ? best60 : best;
            a.rates = rates;
            a.requestRate = requestRate;
            applyRefresh(a);
        }
    }

    initPassthrough(a);
    LOGI("OpenXR ready. cylinder=%d pico=%d passthrough=%d %s", a.hasCylinder, a.hasPicoControllers,
         a.passthroughOk, a.bindingInfo.c_str());
    return true;
}

// ---------------------------------------------------------------- input

void doRecenter(App& a, XrTime t) {
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(a.viewSpace, a.localSpace, t, &loc))) return;
    if (!(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) return;
    a.anchor.orientation = levelled(loc.pose.orientation);
    a.anchor.position = (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ? loc.pose.position
                                                                                     : XrVector3f{0, 0, 0};
    a.anchored = true;
}

void placeMenu(App& a, XrTime t) {
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(a.viewSpace, a.localSpace, t, &loc))) return;
    XrQuaternionf q = levelled(loc.pose.orientation);
    a.menuPose.orientation = q;
    a.menuPose.position = add(loc.pose.position, quatRotate(q, {0, -0.1f, -1.1f}));
}

float deadzone(float v) {
    const float dz = 0.25f;
    if (std::fabs(v) < dz) return 0;
    return (v - std::copysign(dz, v)) / (1 - dz);
}

void showToast(App& a, const std::string& s) {
    a.toast = s;
    a.toastTime = 2.0f;
    a.menuDirty = true;
}

void applyShape(App& a, const ScreenShape& s) {
    a.settings.shape = s;
    a.settingsDirty = true;
    a.idleTime = 0;
}

void applyLook(App& a, const Look& l) {
    static_cast<Look&>(a.settings) = l;
    a.screenDirty = true;
    a.settingsDirty = true;
    a.idleTime = 0;
}

// Changes the selected menu item's value (dir = +1 / -1), or runs it (dir = 0, "A").
void menuActivate(App& a, int dir) {
    Settings& s = a.settings;
    int step = dir == 0 ? 1 : dir;
    auto cyc = [&](int& v, int n) { v = ((v + step) % n + n) % n; };
    switch (a.menuSel) {
        case M_GAME: {
            static int g = -1;
            g = ((g + step) % kGameCount + kGameCount) % kGameCount;
            applyLook(a, kGames[g].look);
            showToast(a, std::string("Preset: ") + kGames[g].name);
            break;
        }
        case M_SHAPE: {
            static int preset = 0;
            preset = ((preset + step) % kPresetCount + kPresetCount) % kPresetCount;
            applyShape(a, kPresets[preset].shape);
            showToast(a, kPresets[preset].name);
            break;
        }
        case M_ROTATE: cyc(s.rotate, 3); break;
        case M_GLOW: cyc(s.glow, 4); break;
        case M_PASSTHROUGH:
            if (!a.passthroughOk) { showToast(a, "Passthrough isn't available to apps on this headset"); return; }
            cyc(s.passthrough, 2);
            break;
        case M_3D: cyc(s.mode3d, 4); a.screenDirty = true; a.slowSeconds = 0; a.graceUntil = nowMs() + 20000; break;
        case M_AI: cyc(s.aiStrength, 3); a.screenDirty = true; break;
        case M_AIPLACE: cyc(s.aiPlace, 3); a.screenDirty = true; break;
        case M_SWAP: cyc(s.swapEyes, 2); break;
        case M_SHARPEN: cyc(s.sharpen, 3); a.screenDirty = true; break;
        case M_SCANLINES: cyc(s.scanlines, 2); a.screenDirty = true; break;
        case M_REFRESH: cyc(s.refresh, 4); applyRefresh(a); break;
        case M_CROP: cyc(s.cropBars, 2); a.crop[0] = a.crop[1] = 0; a.crop[2] = a.crop[3] = 1; a.screenDirty = true; break;
        case M_LOAD1: case M_LOAD2: case M_LOAD3: {
            int i = a.menuSel - M_LOAD1;
            if (!s.profSet[i]) { showToast(a, "Profile " + std::to_string(i + 1) + " is empty"); return; }
            applyLook(a, s.profiles[i]);
            showToast(a, "Loaded profile " + std::to_string(i + 1));
            break;
        }
        case M_SAVE1: case M_SAVE2: case M_SAVE3: {
            if (dir != 0) return;
            int i = a.menuSel - M_SAVE1;
            s.profiles[i] = static_cast<const Look&>(s);
            s.profSet[i] = true;
            showToast(a, "Saved everything to profile " + std::to_string(i + 1));
            break;
        }
        case M_INFO: a.showInfo = !a.showInfo; a.screenDirty = true; break;
        case M_CLOSE: if (dir == 0) a.menuOpen = false; break;
    }
    a.settingsDirty = true;
    a.idleTime = 0;
    a.menuDirty = true;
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
    auto boolean = [&](XrAction act) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = act;
        XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
        xrGetActionStateBoolean(a.session, &gi, &s);
        return s.isActive && s.currentState;
    };
    auto floatv = [&](XrAction act) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = act;
        XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
        xrGetActionStateFloat(a.session, &gi, &s);
        return s.isActive ? s.currentState : 0.0f;
    };

    XrVector2f r = vec2(a.rightStick), l = vec2(a.leftStick);
    bool aDown = boolean(a.buttonA), bDown = boolean(a.buttonB);
    bool aPressed = aDown && !a.aWasDown, bPressed = bDown && !a.bWasDown;
    a.aWasDown = aDown;
    a.bWasDown = bDown;

    if (bPressed) {
        a.menuOpen = !a.menuOpen;
        if (a.menuOpen) { placeMenu(a, t); a.menuDirty = true; }
    }

    if (a.menuOpen) {
        // Either stick: up/down to move, left/right to change; A / X to select.
        float y = deadzone(l.y) + deadzone(r.y), x = deadzone(l.x) + deadzone(r.x);
        int dir = 0;
        if (y > 0.5f) dir = 1; else if (y < -0.5f) dir = 2;
        else if (x > 0.5f) dir = 3; else if (x < -0.5f) dir = 4;
        bool fire = false;
        if (dir != a.menuStickDir) {          // just pushed: act at once
            a.menuStickDir = dir;
            a.menuRepeat = 0;
            fire = dir != 0;
        } else if (dir != 0) {                // held: repeat after a pause
            a.menuRepeat += dt;
            if (a.menuRepeat > 0.45f) { fire = true; a.menuRepeat = 0.3f; }
        }
        if (fire) {
            if (dir == 1) a.menuSel = (a.menuSel + M_COUNT - 1) % M_COUNT;
            if (dir == 2) a.menuSel = (a.menuSel + 1) % M_COUNT;
            if (dir == 3) menuActivate(a, +1);
            if (dir == 4) menuActivate(a, -1);
            a.menuDirty = true;
        }
        if (aPressed) menuActivate(a, 0);
    } else {
        if (aPressed) doRecenter(a, t);
        float ry = deadzone(r.y), rx = deadzone(r.x), ly = deadzone(l.y);
        ScreenShape& s = a.settings.shape;
        if (ry != 0 || rx != 0 || ly != 0) {
            s.distance = clampf(s.distance * std::exp(ry * dt * 0.8f), 0.8f, 30.0f);  // push away / pull closer
            s.width = clampf(s.width * std::exp(rx * dt * 0.8f), 0.5f, 60.0f);        // bigger / smaller
            s.curve = clampf(s.curve + ly * dt * 0.5f, 0.0f, 1.0f);                    // more / less curve
            a.settingsDirty = true;
            a.idleTime = 0;
        }
    }

    // Grab and move: hold grip on either controller; the screen follows your hand.
    for (Hand& h : a.hands) {
        bool held = floatv(h.grab) > 0.6f;
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        bool tracked = XR_SUCCEEDED(xrLocateSpace(h.space, a.localSpace, t, &loc)) &&
                       (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                       (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
        if (held && tracked && !h.grabbing && !a.hands[0].grabbing && !a.hands[1].grabbing) {
            h.grabbing = true;
            h.grabOffset = poseMul(poseInv(loc.pose), a.anchor);
        } else if (!held) {
            if (h.grabbing) { a.settingsDirty = true; a.idleTime = 0; }
            h.grabbing = false;
        }
        if (h.grabbing && tracked) {
            XrPosef p = poseMul(loc.pose, h.grabOffset);
            a.anchor.position = p.position;
            a.anchor.orientation = levelled(p.orientation);
        }
    }

    if (a.settingsDirty) {
        a.idleTime += dt;
        if (a.idleTime > 1.0f && !a.hands[0].grabbing && !a.hands[1].grabbing) {
            saveSettings(a.settings);
            a.settingsDirty = false;
        }
    }
}

// ---------------------------------------------------------------- video and glow

// Planar YUV (0..1, chroma centred on 0) to RGB: JPEG full-range BT.601, or limited-range BT.709 for the phone.
inline void planarToRgb(bool limited, float Y, float U, float V, float rgb[3]) {
    if (limited) {
        Y = (Y - 16.0f / 255.0f) * (255.0f / 219.0f);
        U *= 255.0f / 224.0f;
        V *= 255.0f / 224.0f;
        rgb[0] = Y + 1.5748f * V; rgb[1] = Y - 0.1873f * U - 0.4681f * V; rgb[2] = Y + 1.8556f * U;
    } else {
        rgb[0] = Y + 1.402f * V; rgb[1] = Y - 0.344136f * U - 0.714136f * V; rgb[2] = Y + 1.772f * U;
    }
}

// ---- black bars (letterboxed films): find them and cut them off ----

// Brightness (0..255) of one pixel of the latest frame.
inline int lumaAt(const uvcsrc::Frame& f, int x, int y) {
    if (f.format == uvcsrc::Format::YUY2) return f.data[((size_t)y * f.width + x) * 2];
    return f.data[(size_t)y * f.width + x];
}

// Looks for even black bars top+bottom and/or left+right. Changes the crop only when the same result has
// been seen for about 2 seconds, and ignores dark scenes and one-sided results (e.g. subtitles in a bar).
void detectBars(App& a) {
    const uvcsrc::Frame& f = a.frame;
    if (f.width < 64 || f.height < 64 || f.data.empty()) return;
    bool limited = f.format == uvcsrc::Format::YUY2 || f.limited;
    int thr = limited ? 32 : 18;
    auto rowLit = [&](int y) {
        int n = 0;
        for (int i = 0; i < 64; i++) if (lumaAt(f, (int)((i + 0.5f) * f.width / 64), y) > thr && ++n >= 3) return true;
        return false;
    };
    int top = 0, bot = f.height - 1;
    while (top < f.height / 2 && !rowLit(top)) top++;
    while (bot > f.height / 2 && !rowLit(bot)) bot--;
    auto colLit = [&](int x) {
        int n = 0;
        for (int i = 0; i < 48; i++) {
            int y = top + (int)((i + 0.5f) * (bot - top + 1) / 48);
            if (lumaAt(f, x, y) > thr && ++n >= 3) return true;
        }
        return false;
    };
    int left = 0, right = f.width - 1;
    while (left < f.width / 2 && !colLit(left)) left++;
    while (right > f.width / 2 && !colLit(right)) right--;
    int barT = top, barB = f.height - 1 - bot, barL = left, barR = f.width - 1 - right;
    // Most of the frame dark (a night scene, a fade): no decision.
    if (bot - top < f.height * 0.4f || right - left < f.width * 0.4f) return;
    float c[4] = {0, 0, 1, 1};
    // Only even, matching bars count; small ones (under 2%) are ignored.
    if (std::abs(barT - barB) <= f.height * 0.03f + 4 && std::min(barT, barB) > f.height * 0.02f) {
        int b = std::min(barT, barB) + 2;
        c[1] = (float)b / f.height; c[3] = 1.0f - (float)b / f.height;
    } else if (std::max(barT, barB) > f.height * 0.02f && std::min(barT, barB) <= f.height * 0.02f) {
        return;   // one-sided (subtitles, a dark sky): keep what we have
    }
    if (std::abs(barL - barR) <= f.width * 0.03f + 4 && std::min(barL, barR) > f.width * 0.02f) {
        int b = std::min(barL, barR) + 2;
        c[0] = (float)b / f.width; c[2] = 1.0f - (float)b / f.width;
    } else if (std::max(barL, barR) > f.width * 0.02f && std::min(barL, barR) <= f.width * 0.02f) {
        return;
    }
    bool same = true;
    for (int i = 0; i < 4; i++) same = same && std::fabs(c[i] - a.cropCand[i]) < 0.01f;
    if (!same) { std::copy(c, c + 4, a.cropCand); a.cropCount = 0; return; }
    bool differs = false;
    for (int i = 0; i < 4; i++) differs = differs || std::fabs(c[i] - a.crop[i]) > 0.005f;
    if (differs && ++a.cropCount >= 8) {   // checked every ~4 frames: about 0.5-1 s of the same answer
        std::copy(c, c + 4, a.crop);
        a.cropCount = 0;
        a.screenDirty = true;
    }
}

void computeAverages(App& a) {
    const uvcsrc::Frame& f = a.frame;
    if (f.width <= 0) return;
    for (int gy = 0; gy < App::kAvgH; gy++) {
        for (int gx = 0; gx < App::kAvgW; gx++) {
            float acc[3] = {0, 0, 0};
            const int S = 3;
            for (int sy = 0; sy < S; sy++)
                for (int sx = 0; sx < S; sx++) {
                    float u = (gx + (sx + 0.5f) / S) / App::kAvgW, v = (gy + (sy + 0.5f) / S) / App::kAvgH;
                    if (a.settings.cropBars) { u = a.crop[0] + u * (a.crop[2] - a.crop[0]); v = a.crop[1] + v * (a.crop[3] - a.crop[1]); }
                    int x = std::min(f.width - 1, (int)(u * f.width));
                    int y = std::min(f.height - 1, (int)(v * f.height));
                    float Y, U, V;
                    if (f.format == uvcsrc::Format::YUY2) {
                        const uint8_t* px = f.data.data() + ((size_t)y * f.width + (x & ~1)) * 2;
                        Y = ((x & 1) ? px[2] : px[0]) / 255.0f;
                        U = (px[1] / 255.0f - 0.5f) * (255.0f / 224.0f);
                        V = (px[3] / 255.0f - 0.5f) * (255.0f / 224.0f);
                        Y = (Y - 16.0f / 255.0f) * (255.0f / 219.0f);
                        acc[0] += Y + 1.5748f * V;
                        acc[1] += Y - 0.1873f * U - 0.4681f * V;
                        acc[2] += Y + 1.8556f * U;
                    } else {
                        size_t ySize = (size_t)f.width * f.height, cSize = (size_t)f.chromaW * f.chromaH;
                        int cx = x * f.chromaW / f.width, cy = y * f.chromaH / f.height;
                        Y = f.data[(size_t)y * f.width + x] / 255.0f;
                        U = f.data[ySize + (size_t)cy * f.chromaW + cx] / 255.0f - 0.5f;
                        V = f.data[ySize + cSize + (size_t)cy * f.chromaW + cx] / 255.0f - 0.5f;
                        float rgb[3];
                        planarToRgb(f.limited, Y, U, V, rgb);
                        for (int c = 0; c < 3; c++) acc[c] += rgb[c];
                    }
                }
            for (int c = 0; c < 3; c++) {
                float v = clampf(acc[c] / (S * S), 0, 1);
                // smooth over time so the glow doesn't flicker
                a.avg[gy][gx][c] = a.avgValid ? a.avg[gy][gx][c] * 0.6f + v * 0.4f : v;
            }
        }
    }
    a.avgValid = true;
    a.glowFresh = true;
}

const float kGlowScale = 2.6f;   // glow layer size relative to the screen

// Builds the glow image: picture colours spread outwards from the screen edges and fading away.
void updateGlow(App& a) {
    const Swapchain& sc = a.glowSc;
    const int W = sc.w, H = sc.h;
    std::vector<float> img((size_t)W * H * 4, 0.0f);
    float strength = kGlowStrength[a.settings.glow];
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            // position in screen units (0..1 = on the screen)
            float sx = ((x + 0.5f) / W - 0.5f) * kGlowScale + 0.5f;
            float sy = ((y + 0.5f) / H - 0.5f) * kGlowScale + 0.5f;
            float cx = clampf(sx, 0, 1), cy = clampf(sy, 0, 1);
            float dx = sx - cx, dy = (sy - cy) * 9.0f / 16.0f;
            float d = std::sqrt(dx * dx + dy * dy);
            float fall = std::exp(-d * 3.2f) * strength;
            // sample the averaged picture just inside the nearest edge point
            float gx = clampf(cx * App::kAvgW - 0.5f, 0, App::kAvgW - 1.001f);
            float gy = clampf(cy * App::kAvgH - 0.5f, 0, App::kAvgH - 1.001f);
            int ix = (int)gx, iy = (int)gy;
            float fx = gx - ix, fy = gy - iy;
            float* o = &img[((size_t)y * W + x) * 4];
            for (int c = 0; c < 3; c++) {
                float v = a.avg[iy][ix][c] * (1 - fx) * (1 - fy) + a.avg[iy][ix + 1][c] * fx * (1 - fy) +
                          a.avg[iy + 1][ix][c] * (1 - fx) * fy + a.avg[iy + 1][ix + 1][c] * fx * fy;
                o[c] = v;
            }
            o[3] = fall;
        }
    }
    // soften: two box blurs
    std::vector<float> tmp(img.size());
    for (int pass = 0; pass < 2; pass++) {
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                for (int c = 0; c < 4; c++) {
                    float s = 0; int n = 0;
                    for (int k = -3; k <= 3; k++) {
                        int xx = std::min(W - 1, std::max(0, x + k));
                        s += img[((size_t)y * W + xx) * 4 + c]; n++;
                    }
                    tmp[((size_t)y * W + x) * 4 + c] = s / n;
                }
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                for (int c = 0; c < 4; c++) {
                    float s = 0; int n = 0;
                    for (int k = -3; k <= 3; k++) {
                        int yy = std::min(H - 1, std::max(0, y + k));
                        s += tmp[((size_t)yy * W + x) * 4 + c]; n++;
                    }
                    img[((size_t)y * W + x) * 4 + c] = s / n;
                }
    }
    a.glowPixels.resize((size_t)W * H * 4);
    for (size_t i = 0; i < (size_t)W * H; i++) {
        float al = clampf(img[i * 4 + 3], 0, 1);
        for (int c = 0; c < 3; c++) a.glowPixels[i * 4 + c] = (uint8_t)(clampf(img[i * 4 + c] * al, 0, 1) * 255.0f);
        a.glowPixels[i * 4 + 3] = (uint8_t)(al * 255.0f);
    }
    uploadToSwapchain(a.glowSc, a.glowPixels);
}

// Copies a 256x256 sRGB version of the current frame for the depth model.
void publishSmallFrame(App& a) {
    std::lock_guard<std::mutex> l(g_smallMutex);
    if (g_smallNew) return;   // worker hasn't taken the previous one yet
    const uvcsrc::Frame& f = a.frame;
    const int N = kDepthSize;
    size_t ySize = (size_t)f.width * f.height, cSize = (size_t)f.chromaW * f.chromaH;
    for (int y = 0; y < N; y++) {
        int sy = (int)((y + 0.5f) * f.height / N);
        for (int x = 0; x < N; x++) {
            int sx = (int)((x + 0.5f) * f.width / N);
            float Y, U, V, rgb[3];
            if (f.format == uvcsrc::Format::YUY2) {
                const uint8_t* px = f.data.data() + ((size_t)sy * f.width + (sx & ~1)) * 2;
                Y = (((sx & 1) ? px[2] : px[0]) / 255.0f - 16.0f / 255.0f) * (255.0f / 219.0f);
                U = (px[1] / 255.0f - 0.5f) * (255.0f / 224.0f);
                V = (px[3] / 255.0f - 0.5f) * (255.0f / 224.0f);
                rgb[0] = Y + 1.5748f * V; rgb[1] = Y - 0.1873f * U - 0.4681f * V; rgb[2] = Y + 1.8556f * U;
            } else {
                int cx = sx * f.chromaW / f.width, cy = sy * f.chromaH / f.height;
                Y = f.data[(size_t)sy * f.width + sx] / 255.0f;
                U = f.data[ySize + (size_t)cy * f.chromaW + cx] / 255.0f - 0.5f;
                V = f.data[ySize + cSize + (size_t)cy * f.chromaW + cx] / 255.0f - 0.5f;
                planarToRgb(f.limited, Y, U, V, rgb);
            }
            uint8_t* o = &g_small[((size_t)y * N + x) * 3];
            for (int c = 0; c < 3; c++) o[c] = (uint8_t)(clampf(rgb[c], 0, 1) * 255.0f);
        }
    }
    g_smallNew = true;
}

bool aiActive(const App& a) { return a.settings.mode3d == 3 && a.settings.rotate == 0; }

const char* statusName(int st) {
    switch (st) {
        case 0: return "waiting for capture card";
        case 1: return "opening card";
        case 2: return "streaming";
        case 3: return "card has no usable video mode";
        default: return "card error";
    }
}

// Draws the newest video frame (or the status/info screen) into the screen swapchain if anything changed.
void updateScreen(App& a) {
    // The phone (cast over Wi-Fi) takes over while it's sending; otherwise the capture card.
    bool net = netActive();
    int st = net ? (int)uvcsrc::Status::Streaming : (int)uvcsrc::status();
    bool newFrame = false;
    if (st == (int)uvcsrc::Status::Streaming) {
        newFrame = net ? netLatest(a.netSeq, a.frame) : uvcsrc::latestFrame(a.frameSeq, a.frame);
        if (newFrame) {
            const uvcsrc::Frame& f = a.frame;
            int w = f.width, h = f.height;
            a.videoW = w;
            a.videoH = h;
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            if (f.format == uvcsrc::Format::YUY2) {
                if (a.texW != w / 2 || a.texH != h) {
                    glDeleteTextures(1, &a.videoTex);
                    glGenTextures(1, &a.videoTex);
                    glBindTexture(GL_TEXTURE_2D, a.videoTex);
                    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w / 2, h);
                    a.texW = w / 2;
                    a.texH = h;
                }
                glBindTexture(GL_TEXTURE_2D, a.videoTex);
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
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f.chromaW, f.chromaH, GL_RED, GL_UNSIGNED_BYTE,
                                f.data.data() + ySize);
                glBindTexture(GL_TEXTURE_2D, a.planeTex[2]);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f.chromaW, f.chromaH, GL_RED, GL_UNSIGNED_BYTE,
                                f.data.data() + ySize + cSize);
                a.planar = true;
                a.planarLimited = f.limited;
            }
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            a.haveVideo = true;
            a.statUploads++;
            if (a.videoW != a.lastCropW || a.videoH != a.lastCropH) {   // new source or size: start uncropped
                a.crop[0] = a.crop[1] = 0; a.crop[2] = a.crop[3] = 1;
                a.lastCropW = a.videoW; a.lastCropH = a.videoH;
            }
            if (a.settings.cropBars && (++a.cropCheck % 4) == 0) detectBars(a);
            if (a.settings.glow > 0 && (++a.glowCounter % 2) == 0) computeAverages(a);
            if (aiActive(a)) publishSmallFrame(a);
        }
    }

    // AI 3D: pick up the newest depth map from the worker.
    g_depthWanted = aiActive(a) && a.haveVideo;
    bool newDepth = false;
    {
        std::lock_guard<std::mutex> l(g_depthMutex);
        if (g_depthSeq != a.depthSeq) {
            a.depthSeq = g_depthSeq;
            glBindTexture(GL_TEXTURE_2D, a.depthTex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kDepthSize, kDepthSize, GL_RED, GL_FLOAT, g_depth.data());
            glBindTexture(GL_TEXTURE_2D, a.guideTex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kDepthSize, kDepthSize, GL_RGB, GL_UNSIGNED_BYTE, g_guide.data());
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            a.depthReady = true;
            newDepth = true;
        }
    }

    bool showVideo = st == (int)uvcsrc::Status::Streaming && a.haveVideo && !a.showInfo;
    std::string text;
    if (!showVideo) {
        std::string javaText;
        { std::lock_guard<std::mutex> l(g_javaTextMutex); javaText = g_javaText; }
        char stats[600];
        snprintf(stats, sizeof stats,
                 "\nFrames from card: %.1f/s   shown: %.1f/s   decode: %.1f ms\n"
                 "Headset: %.1f fps, refresh %s%s%s (available: %s)\nPassthrough: %s   Controls: %s",
                 a.cardFps, a.uploadFps, uvcsrc::decodeMs(), a.displayFps,
                 a.refreshRate > 0 ? (std::to_string((int)a.refreshRate) + " Hz").c_str() : "system default",
                 a.refreshNote.c_str(),
                 a.refreshRate > 0 && a.displayFps < a.refreshRate * 0.9f ? "  ** DROPPING FRAMES **" : "  - smooth",
                 a.refreshRates.empty() ? "not reported" : a.refreshRates.c_str(),
                 a.passthroughOk ? "available" : "not available", a.bindingInfo.c_str());
        std::string depthLine;
        {
            std::lock_guard<std::mutex> l(g_depthMutex);
            char d[1200];
            snprintf(d, sizeof d, "\nAI 3D: %s, %.0f ms, %.1f depth maps/s", g_depthInfo.c_str(), g_depthMs, a.depthFps);
            depthLine = d;
        }
        {
            std::lock_guard<std::mutex> l(g_netMutex);
            char d[300];
            snprintf(d, sizeof d, "\nPhone cast: %s%s", g_netStatus.c_str(),
                     net ? (", " + std::to_string((int)(a.netFps + 0.5f)) + " fps, smoothing buffer " +
                            std::to_string((int)g_netDelayMs) + " ms, " + std::to_string(g_netLate) +
                            " frames skipped - showing the phone").c_str() : "");
            depthLine += d;
        }
        text = "BIG SCREEN\n\n" + javaText + "\nVideo: " + statusName(st) + "\n  " + uvcsrc::lastMessage() + stats + depthLine +
               "\n\nB / Y = menu   A / X = recenter   grip = grab & move\n"
               "right stick = distance & size   left stick = curve";
    }
    bool stereo = showVideo && aiActive(a) && a.depthReady;
    bool redraw = newFrame || newDepth || !a.screen.hasImage || a.screenDirty ||
                  (!showVideo && (st != a.drawnStatus || text != a.drawnText));
    if (!redraw) return;
    a.screenDirty = false;

    if (!showVideo) {
        uint8_t bg[3] = {10, 16, 40};
        if (st == (int)uvcsrc::Status::NoFormat || st == (int)uvcsrc::Status::Failed) { bg[0] = 70; bg[1] = 8; bg[2] = 8; }
        else if (st == (int)uvcsrc::Status::Opening || st == (int)uvcsrc::Status::Streaming) { bg[0] = bg[1] = bg[2] = 30; }
        // Biggest text that fits.
        int scale = 2, margin = 60;
        if (countRows(text, (a.screen.w - 2 * margin) / (kGlyphW * 2)) * kGlyphH * 2 > a.screen.h - 2 * margin) scale = 1;
        drawText(a.overlay, a.screen.w, a.screen.h, text, bg, scale, margin);
        glBindTexture(GL_TEXTURE_2D, a.overlayTex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, a.screen.w, a.screen.h, GL_RGBA, GL_UNSIGNED_BYTE, a.overlay.data());
    }

    Swapchain& target = stereo ? a.stereoSc : a.screen;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(target.handle, &ai, &idx))) return;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(target.handle, &wi);

    glBindFramebuffer(GL_FRAMEBUFFER, a.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.images[idx].image, 0);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glUseProgram(a.program);
    glBindVertexArray(a.vao);
    GLuint prog = a.program;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, a.videoTex);
    glUniform1i(glGetUniformLocation(prog, "uTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, a.overlayTex);
    glUniform1i(glGetUniformLocation(prog, "uOverlay"), 1);
    const char* planeNames[3] = {"uY", "uU", "uV"};
    for (int i = 0; i < 3; i++) {
        glActiveTexture(GL_TEXTURE2 + i);
        glBindTexture(GL_TEXTURE_2D, a.planeTex[i]);
        glUniform1i(glGetUniformLocation(prog, planeNames[i]), 2 + i);
    }
    glActiveTexture(GL_TEXTURE0);
    glUniform1i(glGetUniformLocation(prog, "uPlanar"), a.planar ? 1 : 0);
    glUniform1i(glGetUniformLocation(prog, "uLimited"), a.planar && a.planarLimited ? 1 : 0);
    // The screen itself takes the picture's shape (see the layers), so the picture always fills it.
    glUniform2f(glGetUniformLocation(prog, "uFit"), 1.0f, 1.0f);
    if (showVideo && a.settings.cropBars)
        glUniform4f(glGetUniformLocation(prog, "uCrop"), a.crop[0], a.crop[1], a.crop[2], a.crop[3]);
    else
        glUniform4f(glGetUniformLocation(prog, "uCrop"), 0, 0, 1, 1);
    glUniform2i(glGetUniformLocation(prog, "uChroma"), a.chromaW, a.chromaH);
    glUniform2i(glGetUniformLocation(prog, "uVideo"), a.videoW, a.videoH);
    glUniform2i(glGetUniformLocation(prog, "uTarget"), a.screen.w, a.screen.h);
    glUniform1i(glGetUniformLocation(prog, "uLinearize"), a.swapFormat == GL_SRGB8_ALPHA8 ? 1 : 0);
    glUniform1f(glGetUniformLocation(prog, "uSharpen"), kSharpenAmount[a.settings.sharpen]);
    glUniform1f(glGetUniformLocation(prog, "uScanlines"), a.settings.scanlines ? 0.35f : 0.0f);
    glUniform1i(glGetUniformLocation(prog, "uMode"), showVideo ? 0 : 2);
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D, a.depthTex);
    glUniform1i(glGetUniformLocation(prog, "uDepth"), 5);
    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D, a.guideTex);
    glUniform1i(glGetUniformLocation(prog, "uGuide"), 6);
    glActiveTexture(GL_TEXTURE0);
    if (stereo) {
        // Strength is set in real-world terms: the far background never sits further behind the screen than
        // kAiFar of the gap between your eyes, whatever the screen size (more would make the eyes diverge).
        float conv = kAiPlaceConv[a.settings.aiPlace];
        float amount = kAiFar[a.settings.aiStrength] * 0.063f / (2.0f * conv * std::max(0.3f, a.settings.shape.width));
        float maxShift = amount * std::max(conv, 1.0f - conv) + 1e-4f;
        glUniform1f(glGetUniformLocation(prog, "uConv"), conv);
        glUniform1f(glGetUniformLocation(prog, "uDepthAmount"), amount);
        glUniform1f(glGetUniformLocation(prog, "uMaxShift"), maxShift);
        glViewport(0, 0, kRefinedW, kRefinedH);
        glUniform2i(glGetUniformLocation(prog, "uTarget"), kRefinedW, kRefinedH);
        glUniform1i(glGetUniformLocation(prog, "uOffsetX"), 0);
        // Pass 1: upscale the depth map so it follows the current picture's edges.
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, a.refinedTex, 0);
        glUniform1i(glGetUniformLocation(prog, "uMode"), 3);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        // Pass 2: work out each eye's sideways shift from it.
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, a.offsetsTex, 0);
        glActiveTexture(GL_TEXTURE7);
        glBindTexture(GL_TEXTURE_2D, a.refinedTex);
        glUniform1i(glGetUniformLocation(prog, "uRefined"), 7);
        glActiveTexture(GL_TEXTURE0);
        glUniform1i(glGetUniformLocation(prog, "uMode"), 4);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        // Pass 3: the two eyes, into the swapchain image.
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.images[idx].image, 0);
        glUniform1i(glGetUniformLocation(prog, "uMode"), 0);
        glUniform2i(glGetUniformLocation(prog, "uTarget"), a.screen.w, a.screen.h);
        glActiveTexture(GL_TEXTURE8);
        glBindTexture(GL_TEXTURE_2D, a.offsetsTex);
        glUniform1i(glGetUniformLocation(prog, "uOffsets"), 8);
        glActiveTexture(GL_TEXTURE0);
        // Left eye in the left half, right eye in the right half, each shifted by depth.
        for (int eye = 0; eye < 2; eye++) {
            glViewport(eye * a.screen.w, 0, a.screen.w, a.screen.h);
            glUniform1i(glGetUniformLocation(prog, "uOffsetX"), eye * a.screen.w);
            glUniform1f(glGetUniformLocation(prog, "uEye"), eye == 0 ? -1.0f : 1.0f);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
    } else {
        glViewport(0, 0, a.screen.w, a.screen.h);
        glUniform1i(glGetUniformLocation(prog, "uOffsetX"), 0);
        glUniform1f(glGetUniformLocation(prog, "uEye"), 0.0f);
        glUniform1f(glGetUniformLocation(prog, "uDepthAmount"), 0.0f);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(target.handle, &ri);
    target.hasImage = true;
    a.stereoShown = stereo;
    a.drawnStatus = st;
    a.drawnText = text;
}

void updateMenu(App& a) {
    if (!a.menuDirty) return;
    a.menuDirty = false;
    const Settings& s = a.settings;
    auto prof = [&](int i, bool save) {
        std::string t = save ? "Save everything as profile " : "Load profile ";
        t += std::to_string(i + 1);
        if (!save && !s.profSet[i]) t += "   (empty)";
        return t;
    };
    std::string lines[M_COUNT];
    lines[M_GAME] = "Game preset:  < choose >";
    lines[M_SHAPE] = "Screen shape:  < choose >";
    lines[M_ROTATE] = std::string("Rotate:  ") + kRotateNames[s.rotate];
    lines[M_GLOW] = std::string("Ambient glow:  ") + kGlowNames[s.glow];
    lines[M_PASSTHROUGH] = std::string("Passthrough:  ") + (!a.passthroughOk ? "not available" : (s.passthrough ? "On" : "Off"));
    lines[M_3D] = std::string("3D mode:  ") + k3dNames[s.mode3d];
    lines[M_AI] = std::string("AI 3D depth:  ") + kAiNames[s.aiStrength];
    lines[M_AIPLACE] = std::string("AI 3D placement:  ") + kAiPlaceNames[s.aiPlace];
    lines[M_SWAP] = std::string("Swap 3D eyes:  ") + (s.swapEyes ? "On" : "Off");
    lines[M_SHARPEN] = std::string("Sharpen:  ") + kSharpenNames[s.sharpen];
    lines[M_SCANLINES] = std::string("Scanlines:  ") + (s.scanlines ? "On" : "Off");
    lines[M_CROP] = std::string("Crop black bars:  ") + (s.cropBars ? "Auto" : "Off");
    lines[M_REFRESH] = std::string("Refresh rate:  ") + kRefreshNames[s.refresh] +
                       (s.refresh == 0 && a.refreshRate > 0 ? " (now " + std::to_string((int)a.refreshRate) + " Hz)" : "");
    for (int i = 0; i < 3; i++) { lines[M_LOAD1 + i] = prof(i, false); lines[M_SAVE1 + i] = prof(i, true); }
    lines[M_INFO] = std::string("Info screen:  ") + (a.showInfo ? "On" : "Off");
    lines[M_CLOSE] = "Close menu";
    std::string text = "  BIG SCREEN MENU\n";
    for (int i = 0; i < M_COUNT; i++) text += "  " + lines[i] + "\n";
    text += "\n  " + (a.toastTime > 0 ? a.toast : std::string("stick: choose / change    A: select"));
    uint8_t bg[3] = {18, 22, 34};
    drawText(a.overlay, a.menuSc.w, a.menuSc.h, text, bg, 1, 20, a.menuSel + 1, 0);   // see-through menu
    uploadToSwapchain(a.menuSc, a.overlay);
}

// ---------------------------------------------------------------- frame

void renderFrame(App& a, float dt) {
    XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(a.session, &fwi, &fs))) return;
    XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
    xrBeginFrame(a.session, &fbi);

    if (a.state == XR_SESSION_STATE_FOCUSED) handleInput(a, fs.predictedDisplayTime, dt);
    if (!a.anchored) doRecenter(a, fs.predictedDisplayTime);
    if (a.toastTime > 0) { a.toastTime -= dt; if (a.toastTime <= 0) a.menuDirty = true; }

    a.statDisplayFrames++;
    a.statTimer += dt;
    if (a.statTimer >= 1.0f) {
        uint64_t cf = uvcsrc::framesReceived();
        a.cardFps = (cf - a.statCardFrames) / a.statTimer;
        a.uploadFps = a.statUploads / a.statTimer;
        a.displayFps = a.statDisplayFrames / a.statTimer;
        {
            std::lock_guard<std::mutex> l(g_depthMutex);
            a.depthFps = (g_depthCount - a.depthStatCount) / a.statTimer;
            a.depthStatCount = g_depthCount;
        }
        {
            std::lock_guard<std::mutex> l(g_netMutex);
            a.netFps = (g_netCount - a.netStatCount) / a.statTimer;
            a.netStatCount = g_netCount;
        }
        // If the headset can't keep up with the refresh rate it asked for (frames dropped for 4 seconds
        // running while worn), step down to the next rate: steady frames beat dropped ones.
        bool testing;
        { std::lock_guard<std::mutex> l(g_depthMutex); testing = g_depthInfo.rfind("choosing", 0) == 0; }
        if (testing) a.graceUntil = std::max(a.graceUntil, nowMs() + 5000);
        if (a.settings.refresh == 0 && a.requestRate && a.refreshRate > 0 && a.state == XR_SESSION_STATE_FOCUSED &&
            nowMs() > a.graceUntil) {
            a.slowSeconds = a.displayFps < a.refreshRate * 0.85f ? a.slowSeconds + 1 : 0;
            if (a.slowSeconds >= 4) {
                float lower = 0;
                for (float r : a.rates) if (r < a.refreshRate - 1 && r >= 60 && r > lower) lower = r;
                if (lower > 0 && XR_SUCCEEDED(a.requestRate(a.session, lower))) {
                    char n[96];
                    snprintf(n, sizeof n, " (lowered from %.0f Hz: frames were dropping)", a.refreshRate);
                    a.refreshNote = n;
                    a.refreshRate = lower;
                    a.ceiling = lower;
                    LOGI("refresh lowered to %.0f Hz", lower);
                }
                a.slowSeconds = 0;
            }
        }
        // Auto: match the refresh rate to the picture's own frame rate, so every frame is shown the same number
        // of times (24 fps films look smooth at 72 Hz, 30 fps at 90 Hz, 60 fps at 120 Hz). Changes only after the
        // frame rate has been steady for 3 seconds, and never above a rate where frames were dropping.
        if (a.settings.refresh == 0 && a.requestRate && !a.rates.empty() && nowMs() > a.graceUntil) {
            bool netNow = netActive();
            float fps = netNow ? a.netFps : (uvcsrc::status() == uvcsrc::Status::Streaming ? a.cardFps : 0);
            float want = 0;
            std::vector<float> sorted = a.rates;
            std::sort(sorted.begin(), sorted.end());
            if (fps > 45) want = a.autoRate;
            else if (fps > 10) {
                for (float r : sorted) {
                    float k = r / fps;
                    if (k >= 2 && std::fabs(k - std::round(k)) < 0.08f && (a.ceiling == 0 || r <= a.ceiling + 1)) { want = r; break; }
                }
            }
            if (want > 0 && a.ceiling > 0 && want > a.ceiling + 1) want = a.ceiling;
            if (want != a.matchWant) { a.matchWant = want; a.matchCount = 0; }
            else if (want > 0 && ++a.matchCount == 3 && std::fabs(want - a.refreshRate) > 1 &&
                     XR_SUCCEEDED(a.requestRate(a.session, want))) {
                char n[96];
                snprintf(n, sizeof n, " (matched to the picture's %.0f fps)", fps);
                a.refreshNote = n;
                a.refreshRate = want;
                a.slowSeconds = 0;
                a.graceUntil = nowMs() + 5000;
                LOGI("refresh matched to %.0f Hz for %.1f fps", want, fps);
            }
        }
        a.statCardFrames = cf;
        a.statUploads = 0;
        a.statDisplayFrames = 0;
        a.statTimer = 0;
    }

    setPassthrough(a, a.settings.passthrough != 0);
    updateScreen(a);
    bool glowOn = a.settings.glow > 0 && a.avgValid && a.haveVideo && !a.showInfo;
    if (glowOn && a.glowFresh) { updateGlow(a); a.glowFresh = false; }
    if (a.menuOpen) updateMenu(a);

    // Layers, bottom to top: passthrough, glow, screen (one per eye in 3D), menu.
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    XrCompositionLayerPassthroughFB ptLayer{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
    XrCompositionLayerQuad quads[4];
    XrCompositionLayerCylinderKHR cyls[3];
    int nq = 0, nc = 0;

    if (fs.shouldRender) {
        if (a.passthroughRunning) {
            ptLayer.layerHandle = a.passthroughLayer;
            layers.push_back((XrCompositionLayerBaseHeader*)&ptLayer);
        }
        if (a.screen.hasImage && a.anchored) {
            const ScreenShape& s = a.settings.shape;
            float aspect = (float)a.videoW / (float)a.videoH;
            if (a.settings.cropBars && a.haveVideo && !a.showInfo)
                aspect *= (a.crop[2] - a.crop[0]) / std::max(0.1f, a.crop[3] - a.crop[1]);
            float height = s.width / aspect;
            float radius = s.curve > 0.02f ? s.distance / s.curve : 0;
            float angle = radius > 0 ? s.width / radius : 0;
            bool rotated = a.settings.rotate != 0;
            // Vertical (TATE) screens are always flat: a cylinder can only curve sideways.
            bool curved = a.hasCylinder && radius > 0 && angle > 0.01f && !rotated;
            angle = std::min(angle, 2 * kPi * 0.98f);
            XrQuaternionf orient = a.anchor.orientation;
            if (rotated) orient = quatMul(orient, quatAxisAngle(0, 0, 1, a.settings.rotate == 1 ? -kPi / 2 : kPi / 2));
            XrCompositionLayerFlags blend = a.passthroughRunning ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;

            auto addLayer = [&](const Swapchain& sc, XrRect2Di rect, XrEyeVisibility eye, float extraDist,
                                float scale, XrCompositionLayerFlags flags) {
                XrSwapchainSubImage sub{};
                sub.swapchain = sc.handle;
                sub.imageRect = rect;
                if (curved) {
                    XrCompositionLayerCylinderKHR& c = cyls[nc++];
                    c = {XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
                    c.layerFlags = flags;
                    c.space = a.localSpace;
                    c.eyeVisibility = eye;
                    c.subImage = sub;
                    float r = radius + extraDist;
                    c.radius = r;
                    c.centralAngle = std::min(angle * scale * radius / r, 2 * kPi * 0.98f);
                    c.aspectRatio = (r * c.centralAngle) / (height * scale);
                    c.pose.orientation = a.anchor.orientation;
                    c.pose.position = add(a.anchor.position, quatRotate(a.anchor.orientation, {0, 0, -(s.distance - radius)}));
                    layers.push_back((XrCompositionLayerBaseHeader*)&c);
                } else {
                    XrCompositionLayerQuad& q = quads[nq++];
                    q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
                    q.layerFlags = flags;
                    q.space = a.localSpace;
                    q.eyeVisibility = eye;
                    q.subImage = sub;
                    q.pose.orientation = orient;
                    q.pose.position = add(a.anchor.position, quatRotate(a.anchor.orientation, {0, 0, -(s.distance + extraDist)}));
                    q.size = {s.width * scale, height * scale};
                    layers.push_back((XrCompositionLayerBaseHeader*)&q);
                }
            };

            if (glowOn && a.glowSc.hasImage)
                addLayer(a.glowSc, {{0, 0}, {a.glowSc.w, a.glowSc.h}}, XR_EYE_VISIBILITY_BOTH, 0.4f, kGlowScale,
                         XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT);

            int W = a.screen.w, H = a.screen.h;
            int m3d = a.showInfo || !a.haveVideo || rotated ? 0 : a.settings.mode3d;
            bool sw = a.settings.swapEyes != 0;
            if (m3d == 3 && a.stereoShown && a.stereoSc.hasImage) {
                // AI 3D: left half = left eye, right half = right eye.
                XrRect2Di l{{0, 0}, {W, H}}, r{{W, 0}, {W, H}};
                addLayer(a.stereoSc, sw ? r : l, XR_EYE_VISIBILITY_LEFT, 0, 1, blend);
                addLayer(a.stereoSc, sw ? l : r, XR_EYE_VISIBILITY_RIGHT, 0, 1, blend);
            } else if (m3d == 0 || m3d == 3) {
                addLayer(a.screen, {{0, 0}, {W, H}}, XR_EYE_VISIBILITY_BOTH, 0, 1, blend);
            } else {
                // GL images are bottom-up: the top half of the picture is at y = H/2.
                XrRect2Di first = m3d == 1 ? XrRect2Di{{0, 0}, {W / 2, H}} : XrRect2Di{{0, H / 2}, {W, H / 2}};
                XrRect2Di second = m3d == 1 ? XrRect2Di{{W / 2, 0}, {W / 2, H}} : XrRect2Di{{0, 0}, {W, H / 2}};
                addLayer(a.screen, sw ? second : first, XR_EYE_VISIBILITY_LEFT, 0, 1, blend);
                addLayer(a.screen, sw ? first : second, XR_EYE_VISIBILITY_RIGHT, 0, 1, blend);
            }
        }
        if (a.menuOpen && a.menuSc.hasImage) {
            XrCompositionLayerQuad& q = quads[nq++];
            q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            q.space = a.localSpace;
            q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            q.subImage.swapchain = a.menuSc.handle;
            q.subImage.imageRect = {{0, 0}, {a.menuSc.w, a.menuSc.h}};
            q.pose = a.menuPose;
            q.size = {0.9f, 0.9f * a.menuSc.h / a.menuSc.w};
            q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;   // see-through background
            layers.push_back((XrCompositionLayerBaseHeader*)&q);
        }
    }

    XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
    fei.displayTime = fs.predictedDisplayTime;
    fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fei.layerCount = (uint32_t)layers.size();
    fei.layers = layers.data();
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
        ev = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
    }
}

void onAppCmd(android_app*, int32_t) {}

}  // namespace

void android_main(android_app* app) {
    App* ap = new App();   // large (glow buffers): keep it off the stack
    App& a = *ap;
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

    saveSettings(a.settings);
    for (Swapchain* sc : {&a.screen, &a.stereoSc, &a.glowSc, &a.menuSc})
        if (sc->handle) xrDestroySwapchain(sc->handle);
    if (a.session) xrDestroySession(a.session);
    if (a.instance) xrDestroyInstance(a.instance);
    if (a.display != EGL_NO_DISPLAY) {
        eglMakeCurrent(a.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (a.context != EGL_NO_CONTEXT) eglDestroyContext(a.display, a.context);
        if (a.surface != EGL_NO_SURFACE) eglDestroySurface(a.display, a.surface);
        eglTerminate(a.display);
    }
    delete ap;
}
