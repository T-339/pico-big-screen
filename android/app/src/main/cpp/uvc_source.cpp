#include "uvc_source.h"

#include <android/log.h>
#include <libusb.h>
#include <libuvc/libuvc.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

#define LOG_TAG "BigScreenUVC"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace uvcsrc {
namespace {

std::mutex g_apiMutex;        // serialises open/close
std::atomic<int> g_status{(int)Status::NoDevice};
std::mutex g_msgMutex;
std::string g_msg = "no card opened yet";
void setMsg(const std::string& m) { std::lock_guard<std::mutex> l(g_msgMutex); g_msg = m; LOGI("%s", m.c_str()); }

libusb_context* g_usb = nullptr;
uvc_context_t* g_uvc = nullptr;
uvc_device_handle_t* g_devh = nullptr;
std::thread g_eventThread;
std::atomic<bool> g_eventsRunning{false};

// Latest complete frame (written by the libuvc callback thread).
std::mutex g_frameMutex;
std::vector<uint8_t> g_frame;
int g_w = 0, g_h = 0;
uint64_t g_seq = 0;

void frameCallback(uvc_frame_t* frame, void*) {
    if (frame->frame_format != UVC_FRAME_FORMAT_YUYV) return;
    size_t need = (size_t)frame->width * frame->height * 2;
    if (frame->data_bytes < need) return;  // incomplete frame
    std::lock_guard<std::mutex> lock(g_frameMutex);
    g_frame.resize(need);
    memcpy(g_frame.data(), frame->data, need);
    g_w = (int)frame->width;
    g_h = (int)frame->height;
    g_seq++;
}

void eventLoop() {
    while (g_eventsRunning.load()) {
        timeval tv{0, 100000};
        libusb_handle_events_timeout_completed(g_usb, &tv, nullptr);
    }
}

struct Mode { int w, h, fps; };
// Best first. 1080p60 is the target; fall back if the USB link can't carry it.
const Mode kModes[] = {
    {1920, 1080, 60}, {1920, 1080, 50}, {1920, 1080, 30},
    {1280, 720, 60},  {1280, 720, 30},  {1920, 1080, 25},
    {1920, 1080, 20}, {1920, 1080, 10}, {1920, 1080, 5},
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
}

}  // namespace

void open(int fd) {
    std::lock_guard<std::mutex> lock(g_apiMutex);
    shutdownLocked();
    g_status = (int)Status::Opening;

    // Android apps can't enumerate /dev/bus/usb; we only use the fd we were given.
    libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
    int r = libusb_init(&g_usb);
    if (r != 0) { setMsg("libusb_init failed: " + std::to_string(r)); g_status = (int)Status::Failed; return; }

    g_eventsRunning = true;
    g_eventThread = std::thread(eventLoop);

    uvc_error_t res = uvc_init(&g_uvc, g_usb);
    if (res < 0) { setMsg(std::string("uvc_init failed: ") + uvc_strerror(res)); shutdownLocked(); g_status = (int)Status::Failed; return; }

    res = uvc_wrap(fd, g_uvc, &g_devh);
    if (res < 0) { setMsg(std::string("uvc_wrap failed: ") + uvc_strerror(res)); g_devh = nullptr; shutdownLocked(); g_status = (int)Status::Failed; return; }

    // List what the card offers, for the status screen.
    std::string offers;
    for (const uvc_format_desc_t* f = uvc_get_format_descs(g_devh); f; f = f->next) {
        offers += f->bDescriptorSubtype == UVC_VS_FORMAT_MJPEG ? " MJPEG" :
                  f->bDescriptorSubtype == UVC_VS_FORMAT_UNCOMPRESSED ? " " + std::string((const char*)f->fourccFormat, 4) : " other";
        for (const uvc_frame_desc_t* fr = f->frame_descs; fr; fr = fr->next) {
            if (fr->wWidth >= 1280) offers += " " + std::to_string(fr->wWidth) + "x" + std::to_string(fr->wHeight);
        }
        offers += ";";
    }
    setMsg("card offers:" + offers);

    uvc_stream_ctrl_t ctrl;
    const Mode* chosen = nullptr;
    std::string lastErr;
    for (const Mode& m : kModes) {
        if (uvc_get_stream_ctrl_format_size(g_devh, &ctrl, UVC_FRAME_FORMAT_YUYV, m.w, m.h, m.fps) == UVC_SUCCESS) {
            res = uvc_start_streaming(g_devh, &ctrl, frameCallback, nullptr, 0);
            if (res == UVC_SUCCESS) { chosen = &m; break; }
            lastErr = std::to_string(m.w) + "x" + std::to_string(m.h) + "@" + std::to_string(m.fps) + " " + uvc_strerror(res);
        }
    }
    if (!chosen) {
        setMsg("no usable YUY2 mode. last error: " + lastErr + " | offers:" + offers);
        shutdownLocked();
        g_status = (int)Status::NoFormat;
        return;
    }
    setMsg("streaming YUY2 " + std::to_string(chosen->w) + "x" + std::to_string(chosen->h) + "@" + std::to_string(chosen->fps));
    g_status = (int)Status::Streaming;
}

void close() {
    std::lock_guard<std::mutex> lock(g_apiMutex);
    shutdownLocked();
    g_status = (int)Status::NoDevice;
    setMsg("card closed");
}

Status status() { return (Status)g_status.load(); }

uint64_t framesReceived() { std::lock_guard<std::mutex> lock(g_frameMutex); return g_seq; }

std::string lastMessage() { std::lock_guard<std::mutex> l(g_msgMutex); return g_msg; }

bool latestFrame(uint64_t& lastSeq, std::vector<uint8_t>& out, int& width, int& height) {
    std::lock_guard<std::mutex> lock(g_frameMutex);
    if (g_seq == lastSeq || g_frame.empty()) return false;
    out.swap(g_frame);   // hand over the buffer; callback will reallocate
    g_frame.clear();
    width = g_w;
    height = g_h;
    lastSeq = g_seq;
    return true;
}

}  // namespace uvcsrc
