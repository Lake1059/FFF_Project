// SPDX-FileCopyrightText: 2026 1059 Studio
// SPDX-License-Identifier: MIT

#include "pch.h"

// Public 3FP body deliberately does not link Fraunhofer FDK AAC.
//
// libiamf's prebuilt iamf.lib contains an AAC multistream adapter that
// references the fdk-aac C API. The rest of IAMF (Opus/FLAC/PCM) does not need
// it. These stubs keep the linker closure free of fdk-aac code; AAC inside an
// IAMF container is rejected by the decoder path instead of being shipped
// under a non-free codec license.
//
// Keep these symbols C-linkage and ABI-compatible with fdk-aac's public API.
// They are never called for Opus/FLAC/PCM IAMF streams.
//
// aacDecoder_Open always returns nullptr, so the adapter's handle is null. Every
// method below tolerates that null handle explicitly: it returns the decode
// failure code instead of dereferencing a null self, and the IAMF decoder rejects
// the AAC substream with a clear error rather than crashing.

extern "C" {

void* aacDecoder_Open(int /*transportType*/, unsigned int /*nrOfLayers*/) {
    return nullptr;
}

int aacDecoder_ConfigRaw(void* self, unsigned char** /*confArray*/,
                         unsigned int* /*length*/) {
    if (self == nullptr) return 1; // AAC_DEC_UNSUPPORTED_FORMAT
    return 1;
}

int aacDecoder_Fill(void* self, unsigned char** /*pBuffer*/,
                    unsigned int* /*bufferSize*/, unsigned int* /*bytesValid*/) {
    if (self == nullptr) return 1;
    return 1;
}

int aacDecoder_DecodeFrame(void* self, short* /*pTimeData*/,
                           int /*timeDataSize*/, unsigned int /*flags*/) {
    if (self == nullptr) return 1;
    return 1;
}

void aacDecoder_Close(void* /*self*/) {}

void* aacDecoder_GetStreamInfo(void* self) {
    if (self == nullptr) return nullptr;
    return nullptr;
}

int aacDecoder_SetParam(void* self, int /*param*/, int /*value*/) {
    if (self == nullptr) return 1;
    return 1;
}

} // extern "C"
