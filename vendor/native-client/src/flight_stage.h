#pragma once
// Byte lanes: client, auxiliary raster, main renderer, USB sender.
#ifdef ESP_PLATFORM
#ifdef __cplusplus
extern "C"
#endif
void flight_stage(unsigned lane, unsigned stage);
#else
#define flight_stage(lane,stage) ((void)0)
#endif
