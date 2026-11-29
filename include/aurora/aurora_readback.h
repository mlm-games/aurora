#ifndef AURORA_READBACK_H
#define AURORA_READBACK_H
#include <aurora/aurora.h>
#ifdef __cplusplus
extern "C" {
#endif
bool aurora_read_frame_rgba8(uint8_t* dst, uint32_t capacity, uint32_t* width, uint32_t* height);
bool aurora_read_swapchain_rgba8(uint8_t* dst, uint32_t capacity, uint32_t* width, uint32_t* height);
#ifdef __cplusplus
}
#endif
#endif
