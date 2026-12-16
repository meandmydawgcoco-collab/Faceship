// audio_out_none.cpp - build without SDL: the sound is computed but not played.
#include <cstdint>
void audio_out_push(const int16_t*, int, int) {}
void audio_out_set_volume(float) {}
