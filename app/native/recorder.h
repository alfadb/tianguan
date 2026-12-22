// SPDX-License-Identifier: GPL-3.0-or-later
//
// Session recording API (C++ surface for the native recorder).
//
// This header deliberately has no EGL/GLES/OHOS includes: the texture passed
// to recordingSubmitFrame() is a GL texture id (GL_TEXTURE_2D, or
// GL_TEXTURE_EXTERNAL_OES when external=true). Implementations live in the
// recorder translation units; the declarations below are the whole public
// contract.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace tianguan {

struct RecordingOptions {
  bool remoteAudio = false;
  bool microphone = false;
  int echoCancel = 0;  // 0 none / 1 system / 2 software
  bool stems = false;  // false = one mixed track, true = mixed/remote/microphone
};

// Starts recording a session into outPath. frameWidth/frameHeight are the
// remote frame dimensions. Returns 0 on success, non-zero on failure with a
// message in *errorMsg.
int recordingStart(const char* sessionId, const char* outPath, int frameWidth,
                   int frameHeight, const RecordingOptions& opts, std::string* errorMsg);

// Requests the asynchronous finalize (drain encoders, write the trailer).
int recordingStop(const char* sessionId);

// Session teardown: if recording, stops and waits up to 3 s for finalize, then
// releases all resources.
void recordingRelease(const char* sessionId);

// JSON status:
// {"state":"idle|recording|finalizing|saved|error","elapsedMs":N,"path":"...",
//  "width":W,"height":H,"audioTracks":N,"error":"..."}
// No recording for sessionId returns {"state":"idle"}.
std::string recordingStatusJson(const char* sessionId);

// Called on the render thread after the display swap, with the current GL
// context already current. texture is GL_TEXTURE_2D or, when external=true,
// GL_TEXTURE_EXTERNAL_OES. texMatrix16 is a 4x4 column-major matrix or nullptr.
// frameWidth/frameHeight are the current remote frame dimensions used for the
// contain/letterbox viewport; values <= 0 fall back to the recording start
// dimensions. newFrame=true is a freshly rendered frame (submitted at most once
// per 33 ms); newFrame=false repeats the previous frame to keep the timeline
// alive while the desktop is static (submitted at most once per 1000 ms). Any
// call while the recording is finalizing lets the render thread claim finish().
void recordingSubmitFrame(const char* sessionId, unsigned texture, bool external,
                          const float* texMatrix16, int frameWidth, int frameHeight,
                          bool newFrame);

// Lightweight allocation-free query: true while sessionId has a recording in
// progress (state recording or finalizing). Safe to call from the render loop.
bool recordingActiveFor(const char* sessionId);

// Called on the audio callback thread; non-blocking. S16LE interleaved.
void recordingPushRemotePcm(const char* sessionId, const int16_t* data, size_t frames,
                            int sampleRate, int channels);

// Called on the renderer callback thread with the PCM the local renderer
// actually wrote (silence when muted); non-blocking and independent of
// remoteAudio. Feeds the software AEC reference.
void recordingPushPlaybackPcm(const char* sessionId, const int16_t* data,
                              size_t frames, int sampleRate, int channels);

}  // namespace tianguan
