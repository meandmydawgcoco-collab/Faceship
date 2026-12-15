// ios.h - interface for PC versions of the Wii's IOS devices.
#pragma once
#include <cstdint>
#include <string>
#include <memory>
#include <functional>

constexpr int32_t IOS_PENDING = 0x7FFFFFFF;   // "answer later" (stays parked)

struct IosDevice {
    virtual ~IosDevice() = default;
    virtual int32_t openResult() { return 0; }   // negative = refuse the open
    virtual int32_t read(uint32_t buf, uint32_t len)  { (void)buf; (void)len; return -4; }
    virtual int32_t write(uint32_t buf, uint32_t len) { (void)buf; return (int32_t)len; }
    virtual int32_t seek(int32_t off, int32_t whence) { (void)off; (void)whence; return -4; }
    virtual int32_t ioctl(uint32_t cmd, uint32_t in, uint32_t inLen, uint32_t out, uint32_t outLen) {
        (void)cmd; (void)in; (void)inLen; (void)out; (void)outLen; return 0; }
    virtual int32_t ioctlv(uint32_t cmd, uint32_t nIn, uint32_t nIo, uint32_t vec) {
        (void)cmd; (void)nIn; (void)nIo; (void)vec; return 0; }
};

using DeviceFactory = std::function<std::unique_ptr<IosDevice>(const std::string& path, uint32_t mode)>;
// A path ending in '/' handles every path that starts with it.
void ios_register_device(const char* path, DeviceFactory f);
int32_t ios_open(const std::string& path, uint32_t mode);
std::string guest_string(uint32_t a, size_t max = 256);

// Ioctlv vectors: an array of {address, length} pairs in game memory.
struct IoVec { uint32_t addr, len; };
#include "ppc.h"
inline IoVec iovec(uint32_t vec, uint32_t i) { return { ld32(vec + i * 8), ld32(vec + i * 8 + 4) }; }
