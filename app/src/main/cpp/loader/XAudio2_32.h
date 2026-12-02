#pragma once

#include <cstdint>

namespace hyperplay::xaudio2_32 {

// Crea un objeto IXAudio2 (DirectX SDK June 2010 / XAudio2.7) en memoria baja (< 4 GB) sobre AAudio.
uint32_t create();

}  // namespace hyperplay::xaudio2_32
