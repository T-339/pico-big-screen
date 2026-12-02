#include "uvc_source.h"

#include <android/log.h>
#include <libusb.h>
#include <libuvc/libuvc.h>
#include <turbojpeg.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

#define LOG_TAG "BigScreenUVC"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace uvcsrc {
namespace {

std::mutex g_apiMutex;  // serialises open/close
std::atomic<int> g_status{(int)Status::NoDevice};
std::mutex g_msgMutex;
std::string g_msg = "no card opened yet";
void setMsg(const std::string& m) {
    std::lock_guard<std::mutex> l(g_msgMutex);
    g_msg = m;
    LOGI("%s", m.c_str());
}

libusb_context* g_usb = nullptr;
uvc_context_t* g_uvc = nullptr;
uvc_device_handle_t* g_devh = nullptr;
std::thread g_eventThread;
std::atomic<bool> g_eventsRunning{false};
tjhandle g_tj = nullptr;  // used only on libuvc's callback thread

// Latest complete frame (written by the libuvc callback thread).
std::mutex g_frameMutex;
Frame g_frame;
uint64_t g_seq = 0;
Frame g_work;  // decode buffer, callback thread only
std::atomic<float> g_decodeMs{0};

void publish(Frame& f) {
    std::lock_guard<std::mutex> lock(g_frameMutex);
    std::swap(g_frame, f);
    g_seq++;
}

void frameCallback(uvc_frame_t* frame, void*) {
    if (frame->frame_format == UVC_FRAME_FORMAT_YUYV) {
        size_t need = (size_t)frame->width * frame->height * 2;
        if (frame->data_bytes < need) return;  // incomplete frame
        g_work.format = Format::YUY2;
        g_work.width = (int)frame->width;
        g_work.height = (int)frame->height;
        g_work.data.resize(need);
        memcpy(g_work.data.data(), frame->data, need);
        publish(g_work);
    } else if (frame->frame_format == UVC_FRAME_FORMAT_MJPEG && g_tj) {
        auto t0 = std::chrono::steady_clock::now();
        const unsigned char* jpg = (const unsigned char*)frame->data;
        if (tj3DecompressHeader(g_tj, jpg, frame->data_bytes) != 0) return;
        int w = tj3Get(g_tj, TJPARAM_JPEGWIDTH), h = tj3Get(g_tj, TJPARAM_JPEGHEIGHT);
        int ss = tj3Get(g_tj, TJPARAM_SUBSAMP);
        if (w <= 0 || h <= 0 || ss < 0 || ss == TJSAMP_GRAY) return;
        int cw = tj3YUVPlaneWidth(1, w, ss), ch = tj3YUVPlaneHeight(1, h, ss);
        size_t ySize = (size_t)w * h, cSize = (size_t)cw * ch;
        g_work.data.resize(ySize + 2 * cSize);
        unsigned char* planes[3] = {g_work.data.data(), g_work.data.data() + ySize,
                                    g_work.data.data() + ySize + cSize};
        int strides[3] = {w, cw, cw};
        if (tj3DecompressToYUVPlanes8(g_tj, jpg, frame->data_bytes, planes, strides) != 0) {
            // A corrupt frame now and then is normal for MJPEG over USB; just skip it.
            return;
        }
        g_work.format = Format::Planar;
        g_work.width = w;
        g_work.height = h;
        g_work.chromaW = cw;
        g_work.chromaH = ch;
        float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
        g_decodeMs = g_decodeMs.load() * 0.95f + ms * 0.05f;
        publish(g_work);
    }
}

void eventLoop() {
    while (g_eventsRunning.load()) {
        timeval tv{0, 100000};
        libusb_handle_events_timeout_completed(g_usb, &tv, nullptr);
    }
}

struct Mode { uvc_frame_format fmt; int w, h, fps; const char* name; };
// Best first. Uncompressed is best when USB 3 can carry it; MJPEG makes 1080p60 fit through USB 2.
const Mode kModes[] = {
    {UVC_FRAME_FORMAT_YUYV, 1920, 1080, 60, "YUY2"},  {UVC_FRAME_FORMAT_YUYV, 1920, 1080, 50, "YUY2"},
    {UVC_FRAME_FORMAT_MJPEG, 1920, 1080, 60, "MJPEG"}, {UVC_FRAME_FORMAT_MJPEG, 1920, 1080, 50, "MJPEG"},
    {UVC_FRAME_FORMAT_YUYV, 1280, 720, 60, "YUY2"},   {UVC_FRAME_FORMAT_MJPEG, 1280, 720, 60, "MJPEG"},
    {UVC_FRAME_FORMAT_YUYV, 1920, 1080, 30, "YUY2"},  {UVC_FRAME_FORMAT_MJPEG, 1920, 1080, 30, "MJPEG"},
    {UVC_FRAME_FORMAT_YUYV, 1280, 720, 30, "YUY2"},   {UVC_FRAME_FORMAT_MJPEG, 1280, 720, 30, "MJPEG"},
    {UVC_FRAME_FORMAT_YUYV, 1920, 1080, 10, "YUY2"},  {UVC_FRAME_FORMAT_YUYV, 1920, 1080, 5, "YUY2"},
};

void shutdownLocked() {
    if (g_devh) {
        uvc_stop_streaming(g_devh);
        uvc_close(g_devh);
        g_devh = nullptr;
    }
    if (g_eventsRunning.load()) {
        g_eventsRunning = false;
        if (g_eventThread.joinable()) g_eventThread.join();
    }
    if (g_uvc) { uvc_exit(g_uvc); g_uvc = nullptr; }
    if (g_usb) { libusb_exit(g_usb); g_usb = nullptr; }
    if (g_tj) { tj3Destroy(g_tj); g_tj = nullptr; }
}

void fail(Status s, const std::string& m) {
    setMsg(m);
    shutdownLocked();
    g_status = (int)s;
}

}  // namespace

void open(int fd) {
    std::lock_guard<std::mutex> lock(g_apiMutex);
    shutdownLocked();
    g_status = (int)Status::Opening;
    g_decodeMs = 0;
    g_tj = tj3Init(TJINIT_DECOMPRESS);
    if (g_tj) tj3Set(g_tj, TJPARAM_FASTDCT, 1);

    // Android apps can't enumerate /dev/bus/usb; we only use the fd we were given.
    libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
    int r = libusb_init(&g_usb);
    if (r != 0) { g_usb = nullptr; fail(Status::Failed, "libusb_init failed: " + std::to_string(r)); return; }

    g_eventsRunning = true;
    g_eventThread = std::thread(eventLoop);

    uvc_error_t res = uvc_init(&g_uvc, g_usb);
    if (res < 0) { g_uvc = nullptr; fail(Status::Failed, std::string("uvc_init failed: ") + uvc_strerror(res)); return; }

    res = uvc_wrap(fd, g_uvc, &g_devh);
    if (res < 0) { g_devh = nullptr; fail(Status::Failed, std::string("uvc_wrap failed: ") + uvc_strerror(res)); return; }

    std::string lastErr;
    for (const Mode& m : kModes) {
        uvc_stream_ctrl_t ctrl;
        if (uvc_get_stream_ctrl_format_size(g_devh, &ctrl, m.fmt, m.w, m.h, m.fps) != UVC_SUCCESS) continue;
        res = uvc_start_streaming(g_devh, &ctrl, frameCallback, nullptr, 0);
        if (res == UVC_SUCCESS) {
            setMsg(std::string("streaming ") + m.name + " " + std::to_string(m.w) + "x" + std::to_string(m.h) +
                   "@" + std::to_string(m.fps));
            g_status = (int)Status::Streaming;
            return;
        }
        lastErr = std::string(m.name) + " " + std::to_string(m.w) + "x" + std::to_string(m.h) + "@" +
                  std::to_string(m.fps) + ": " + uvc_strerror(res);
    }
    fail(Status::NoFormat, "no usable video mode. last error: " + lastErr);
}

void close() {
    std::lock_guard<std::mutex> lock(g_apiMutex);
    shutdownLocked();
    g_status = (int)Status::NoDevice;
    setMsg("card closed");
}

Status status() { return (Status)g_status.load(); }

std::string lastMessage() {
    std::lock_guard<std::mutex> l(g_msgMutex);
    return g_msg;
}

uint64_t framesReceived() {
    std::lock_guard<std::mutex> lock(g_frameMutex);
    return g_seq;
}

float decodeMs() { return g_decodeMs.load(); }

bool latestFrame(uint64_t& lastSeq, Frame& out) {
    std::lock_guard<std::mutex> lock(g_frameMutex);
    if (g_seq == lastSeq || g_frame.data.empty()) return false;
    std::swap(out, g_frame);  // hand over the buffer; the old one gets reused
    g_frame.data.clear();
    lastSeq = g_seq;
    return true;
}

}  // namespace uvcsrc
