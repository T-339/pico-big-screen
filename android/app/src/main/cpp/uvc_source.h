#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Reads video from a USB capture card via libusb + libuvc.
// Android hands us an already-opened USB file descriptor (see MainActivity.java).
// Uncompressed YUY2 is used when the USB link is fast enough (USB 3); otherwise MJPEG,
// which is decoded here (libjpeg-turbo) into planar YUV for the GPU to convert.
namespace uvcsrc {

enum class Status : int {
    NoDevice = 0,     // waiting for a capture card
    Opening = 1,
    Streaming = 2,
    NoFormat = 3,     // card found but no mode we can use
    Failed = 4,       // USB / streaming error
};

enum class Format : int { YUY2 = 0, Planar = 1 };

struct Frame {
    Format format = Format::YUY2;
    int width = 0, height = 0;
    // YUY2: data holds width*height*2 bytes.
    // Planar: data holds Y (width*height), then U and V (chromaW*chromaH each). Full-range BT.601 (JPEG).
    int chromaW = 0, chromaH = 0;
    bool limited = false;   // Planar only: true = limited-range BT.709 (phone cast) instead of full-range BT.601
    std::vector<uint8_t> data;
};

void open(int fd);
void close();
Status status();
std::string lastMessage();      // human-readable detail for the on-screen status
uint64_t framesReceived();      // total frames received (and decoded) from the card
float decodeMs();               // average MJPEG decode time, 0 for YUY2

// If a newer frame than `lastSeq` exists, swaps it into `out` and returns true.
bool latestFrame(uint64_t& lastSeq, Frame& out);

}  // namespace uvcsrc
