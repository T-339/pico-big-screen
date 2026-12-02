#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Reads YUY2 video from a USB capture card via libusb + libuvc.
// Android hands us an already-opened USB file descriptor (see MainActivity.java).
namespace uvcsrc {

enum class Status : int {
    NoDevice = 0,     // waiting for a capture card
    Opening = 1,
    Streaming = 2,
    NoFormat = 3,     // card found but no YUY2 mode we can use
    Failed = 4,       // USB / streaming error
};

void open(int fd);
void close();
Status status();
std::string lastMessage();
uint64_t framesReceived();   // total complete frames received from the card   // human-readable detail for the on-screen status

// If a newer frame than `lastSeq` exists, copies it into `out` (YUY2, width*height*2 bytes)
// and returns true.
bool latestFrame(uint64_t& lastSeq, std::vector<uint8_t>& out, int& width, int& height);

}  // namespace uvcsrc
