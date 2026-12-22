// SPDX-License-Identifier: GPL-3.0-or-later
//
// Video track for session recording (see recorder_video.h).
//
// Pipeline: the render thread's remote frame (GL_TEXTURE_2D or
// GL_TEXTURE_EXTERNAL_OES) is redrawn with a minimal fullscreen shader into an
// EGL window surface owned by an OH_VideoEncoder in SURFACE mode. The encoder
// is fed through that surface (no CPU readback, no extra RGBA buffer), and its
// encoded H.264 output buffers are handed to the shared OH_AVMuxer.
//
// Threading:
//   * submit() runs on the render thread with the renderer's GL context
//     current. It temporarily makes the encoder EGLSurface current with that
//     same context, draws, swaps with SET_UI_TIMESTAMP, restores the renderer's
//     surface/context and the GL state it touched.
//   * OnNewOutputBuffer/OnError run on AVCodec callback threads. Output buffers
//     are written to the muxer and then always returned with
//     OH_VideoEncoder_FreeOutputBuffer (the muxer does not take ownership).
//   * eos/error flags are guarded by mutex_ and wake waitEos() via cv_.
#include "recorder_video.h"

#include "render.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <hilog/log.h>

#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videoencoder.h>
#include <multimedia/player_framework/native_avformat.h>
#include <multimedia/player_framework/native_avmuxer.h>
#include <native_window/external_window.h>

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace tianguan {
namespace record {
namespace {

const char* kTag = "TianguanRecord";
const unsigned int kDomain = 0x0000;
const int kFrameRate = 30;
// Fallback sample interval for 30 fps: 1/30 s in microseconds.
const int64_t kFallbackFrameIntervalUs = 33333;

void LogWarn(const char* format, ...) {
  char line[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "%{public}s", line);
}

void LogInfo(const char* format, ...) {
  char line[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "%{public}s", line);
}

void SetError(std::string* errorMsg, const std::string& message) {
  if (errorMsg != nullptr) *errorMsg = message;
}

int64_t BitrateForSize(int width, int height) {
  if (width <= 1280 && height <= 720) return 6000000;
  if (width <= 1920 && height <= 1080) return 8000000;
  if (width <= 2560 && height <= 1440) return 16000000;
  return 25000000;
}

GLuint CompileShader(GLenum type, const char* source, std::string* error) {
  GLuint shader = glCreateShader(type);
  if (shader == 0) {
    *error = "glCreateShader returned 0";
    return 0;
  }
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint compiled = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
  if (compiled != GL_TRUE) {
    GLint logLength = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLength);
    std::string log(static_cast<size_t>(logLength > 1 ? logLength : 1), '\0');
    if (logLength > 1) glGetShaderInfoLog(shader, logLength, nullptr, &log[0]);
    *error = std::string("shader compile failed: ") + log.c_str();
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

// Builds the per-variant shader program. The fragment sampler is selected by
// the EXTERNAL macro (#define 1 / 0) so the same minimal shader serves both
// GL_TEXTURE_2D and GL_TEXTURE_EXTERNAL_OES frames. GLSL ES 1.00 syntax
// (texture2D/attribute/varying) is intentional: it works on the ES3 context
// render.cxx creates and on its ES2 fallback, matching render.cxx's shaders.
GLuint BuildProgram(bool external, GLint* textureLoc, GLint* matrixLoc,
                    std::string* error) {
  static const char* kVertexSource =
      "attribute vec2 aPosition;\n"
      "attribute vec2 aTexCoord;\n"
      "uniform mat4 uTexMatrix;\n"
      "varying vec2 vTexCoord;\n"
      "void main() {\n"
      "  vTexCoord = (uTexMatrix * vec4(aTexCoord, 0.0, 1.0)).xy;\n"
      "  gl_Position = vec4(aPosition, 0.0, 1.0);\n"
      "}\n";
  static const char* kFragmentSource2d =
      "#define EXTERNAL 0\n"
      "precision mediump float;\n"
      "varying vec2 vTexCoord;\n"
      "#if EXTERNAL\n"
      "uniform samplerExternalOES uTexture;\n"
      "#else\n"
      "uniform sampler2D uTexture;\n"
      "#endif\n"
      "void main() {\n"
      "  vec4 texel = texture2D(uTexture, vTexCoord);\n"
      "  gl_FragColor = vec4(texel.bgr, 1.0);\n"
      "}\n";
  static const char* kFragmentSourceExternal =
      "#extension GL_OES_EGL_image_external : require\n"
      "#define EXTERNAL 1\n"
      "precision mediump float;\n"
      "varying vec2 vTexCoord;\n"
      "#if EXTERNAL\n"
      "uniform samplerExternalOES uTexture;\n"
      "#else\n"
      "uniform sampler2D uTexture;\n"
      "#endif\n"
      "void main() {\n"
      "  gl_FragColor = texture2D(uTexture, vTexCoord);\n"
      "}\n";
  const char* fragmentSource = external ? kFragmentSourceExternal : kFragmentSource2d;
  GLuint vertex = CompileShader(GL_VERTEX_SHADER, kVertexSource, error);
  if (vertex == 0) return 0;
  GLuint fragment = CompileShader(GL_FRAGMENT_SHADER, fragmentSource, error);
  if (fragment == 0) {
    glDeleteShader(vertex);
    return 0;
  }
  GLuint program = glCreateProgram();
  if (program == 0) {
    *error = "glCreateProgram returned 0";
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    return 0;
  }
  glAttachShader(program, vertex);
  glAttachShader(program, fragment);
  glBindAttribLocation(program, 0, "aPosition");
  glBindAttribLocation(program, 1, "aTexCoord");
  glLinkProgram(program);
  glDeleteShader(vertex);
  glDeleteShader(fragment);
  GLint linked = GL_FALSE;
  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  if (linked != GL_TRUE) {
    GLint logLength = 0;
    glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLength);
    std::string log(static_cast<size_t>(logLength > 1 ? logLength : 1), '\0');
    if (logLength > 1) glGetProgramInfoLog(program, logLength, nullptr, &log[0]);
    *error = std::string("program link failed: ") + log.c_str();
    glDeleteProgram(program);
    return 0;
  }
  *textureLoc = glGetUniformLocation(program, "uTexture");
  *matrixLoc = glGetUniformLocation(program, "uTexMatrix");
  return program;
}

// Same EGLConfig selection as render.cxx's window surface: prefer a config
// supporting both window and pbuffer, then window-only, then ES2.
EGLConfig ChooseWindowConfig(EGLDisplay display) {
  EGLint configAttributes[] = {
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_NONE};
  EGLint configCount = 0;
  EGLConfig chosen = nullptr;
  if (eglChooseConfig(display, configAttributes, &chosen, 1, &configCount) != EGL_TRUE ||
      configCount < 1) {
    configAttributes[1] = EGL_WINDOW_BIT;
    configCount = 0;
    if (eglChooseConfig(display, configAttributes, &chosen, 1, &configCount) != EGL_TRUE ||
        configCount < 1) {
      configAttributes[3] = EGL_OPENGL_ES2_BIT;
      configCount = 0;
      if (eglChooseConfig(display, configAttributes, &chosen, 1, &configCount) != EGL_TRUE ||
          configCount < 1) {
        return nullptr;
      }
    }
  }
  return chosen;
}

class VideoTrackImpl : public VideoTrack {
 public:
  VideoTrackImpl() {}
  ~VideoTrackImpl() override { destroy(); }

  bool attach(OH_AVMuxer* muxer, int32_t* trackIndex, std::string* errorMsg) override;
  bool start(int width, int height, std::string* errorMsg) override;
  bool submit(unsigned texture, bool external, const float* texMatrix16,
              int frameWidth, int frameHeight, int64_t ptsUs) override;
  void endOfStream() override;
  bool waitEos(int timeoutMs) override;
  void destroy() override;

 private:
  static void OnError(OH_AVCodec* codec, int32_t errorCode, void* userData);
  static void OnStreamChanged(OH_AVCodec* codec, OH_AVFormat* format, void* userData);
  static void OnNeedInputBuffer(OH_AVCodec* codec, uint32_t index, OH_AVBuffer* buffer,
                                 void* userData);
  static void OnNewOutputBuffer(OH_AVCodec* codec, uint32_t index, OH_AVBuffer* buffer,
                                 void* userData);

  void handleOutputBuffer(OH_AVCodec* codec, uint32_t index, OH_AVBuffer* buffer);
  bool ensureProgram(bool external, std::string* errorMsg);
  void destroyPrograms();

  int remoteWidth_ = 0;
  int remoteHeight_ = 0;
  int encWidth_ = 0;
  int encHeight_ = 0;
  bool started_ = false;
  bool encoderStarted_ = false;
  bool attached_ = false;

  OH_AVMuxer* muxer_ = nullptr;
  int32_t trackIndex_ = -1;
  OH_AVCodec* codec_ = nullptr;
  OHNativeWindow* window_ = nullptr;

  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLSurface encSurface_ = EGL_NO_SURFACE;
  GLuint program2d_ = 0;
  GLuint programExternal_ = 0;
  GLint texLoc2d_ = -1;
  GLint matLoc2d_ = -1;
  GLint texLocExternal_ = -1;
  GLint matLocExternal_ = -1;
  GLuint vbo_ = 0;

  std::mutex mutex_;
  std::condition_variable cv_;
  bool eos_ = false;
  bool error_ = false;
  int32_t errorCode_ = 0;

  // Output-callback-only state: PTS normalization and fallback logging.
  int64_t basePts_ = 0;
  int64_t lastPts_ = 0;
  bool haveBasePts_ = false;
  int64_t frameCount_ = 0;
  bool loggedPtsFallback_ = false;
  bool loggedUiTimestampFailure_ = false;
  bool loggedSwapFailure_ = false;
  bool loggedWriteFailure_ = false;
  // Last remote frame size used for the contain viewport (for change-only log).
  int loggedFrameWidth_ = 0;
  int loggedFrameHeight_ = 0;
};

bool VideoTrackImpl::attach(OH_AVMuxer* muxer, int32_t* trackIndex, std::string* errorMsg) {
  if (muxer == nullptr || trackIndex == nullptr) {
    SetError(errorMsg, "video attach: null muxer or trackIndex");
    return false;
  }
  if (attached_) {
    SetError(errorMsg, "video attach: already attached");
    return false;
  }
  if (encWidth_ <= 0 || encHeight_ <= 0) {
    SetError(errorMsg, "video attach: start() must be called before attach()");
    return false;
  }
  OH_AVFormat* format = OH_AVFormat_Create();
  if (format == nullptr) {
    SetError(errorMsg, "video attach: OH_AVFormat_Create failed");
    return false;
  }
  OH_AVFormat_SetStringValue(format, OH_MD_KEY_CODEC_MIME, OH_AVCODEC_MIMETYPE_VIDEO_AVC);
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_WIDTH, static_cast<int32_t>(encWidth_));
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_HEIGHT, static_cast<int32_t>(encHeight_));
  OH_AVFormat_SetDoubleValue(format, OH_MD_KEY_FRAME_RATE, 30.0);
  int32_t index = -1;
  OH_AVErrCode result = OH_AVMuxer_AddTrack(muxer, &index, format);
  OH_AVFormat_Destroy(format);
  if (result != AV_ERR_OK) {
    SetError(errorMsg, "video attach: OH_AVMuxer_AddTrack failed: " +
                           std::to_string(static_cast<int>(result)));
    return false;
  }
  muxer_ = muxer;
  trackIndex_ = index;
  attached_ = true;
  *trackIndex = index;
  return true;
}

bool VideoTrackImpl::start(int width, int height, std::string* errorMsg) {
  if (started_) {
    SetError(errorMsg, "video start: already started");
    return false;
  }
  if (width <= 0 || height <= 0) {
    SetError(errorMsg, "video start: invalid frame size");
    return false;
  }
  remoteWidth_ = width;
  remoteHeight_ = height;
  // Encoder dimensions are rounded up to even values.
  encWidth_ = (width + 1) & ~1;
  encHeight_ = (height + 1) & ~1;

  // Prefer the hardware encoder advertised for H.264; fall back to the generic
  // MIME lookup when no hardware capability (or its name) is available.
  OH_AVCodec* codec = nullptr;
  OH_AVCapability* capability = OH_AVCodec_GetCapabilityByCategory(
      OH_AVCODEC_MIMETYPE_VIDEO_AVC, true, OH_AVCodecCategory::HARDWARE);
  if (capability != nullptr) {
    const char* name = OH_AVCapability_GetName(capability);
    if (name != nullptr) codec = OH_VideoEncoder_CreateByName(name);
  }
  if (codec == nullptr) {
    codec = OH_VideoEncoder_CreateByMime(OH_AVCODEC_MIMETYPE_VIDEO_AVC);
  }
  if (codec == nullptr) {
    SetError(errorMsg, "video start: OH_VideoEncoder creation failed");
    return false;
  }
  codec_ = codec;

  OH_AVCodecCallback callbacks;
  std::memset(&callbacks, 0, sizeof(callbacks));
  callbacks.onError = &VideoTrackImpl::OnError;
  callbacks.onStreamChanged = &VideoTrackImpl::OnStreamChanged;
  callbacks.onNeedInputBuffer = &VideoTrackImpl::OnNeedInputBuffer;
  callbacks.onNewOutputBuffer = &VideoTrackImpl::OnNewOutputBuffer;
  OH_AVErrCode result = OH_VideoEncoder_RegisterCallback(codec_, callbacks, this);
  if (result != AV_ERR_OK) {
    SetError(errorMsg, "video start: OH_VideoEncoder_RegisterCallback failed: " +
                           std::to_string(static_cast<int>(result)));
    destroy();
    return false;
  }

  OH_AVFormat* format = OH_AVFormat_Create();
  if (format == nullptr) {
    SetError(errorMsg, "video start: OH_AVFormat_Create failed");
    destroy();
    return false;
  }
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_WIDTH, static_cast<int32_t>(encWidth_));
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_HEIGHT, static_cast<int32_t>(encHeight_));
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_PIXEL_FORMAT, AV_PIXEL_FORMAT_SURFACE_FORMAT);
  OH_AVFormat_SetDoubleValue(format, OH_MD_KEY_FRAME_RATE, 30.0);
  OH_AVFormat_SetLongValue(format, OH_MD_KEY_BITRATE,
                          BitrateForSize(remoteWidth_, remoteHeight_));
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_I_FRAME_INTERVAL, 2000);
  result = OH_VideoEncoder_Configure(codec_, format);
  OH_AVFormat_Destroy(format);
  if (result != AV_ERR_OK) {
    SetError(errorMsg, "video start: OH_VideoEncoder_Configure failed: " +
                           std::to_string(static_cast<int>(result)));
    destroy();
    return false;
  }

  // GetSurface must be called after Configure and before Prepare; the
  // application owns the returned native window.
  OHNativeWindow* window = nullptr;
  result = OH_VideoEncoder_GetSurface(codec_, &window);
  if (result != AV_ERR_OK || window == nullptr) {
    SetError(errorMsg, "video start: OH_VideoEncoder_GetSurface failed: " +
                           std::to_string(static_cast<int>(result)));
    destroy();
    return false;
  }
  window_ = window;

  result = OH_VideoEncoder_Prepare(codec_);
  if (result != AV_ERR_OK) {
    SetError(errorMsg, "video start: OH_VideoEncoder_Prepare failed: " +
                           std::to_string(static_cast<int>(result)));
    destroy();
    return false;
  }
  result = OH_VideoEncoder_Start(codec_);
  if (result != AV_ERR_OK) {
    SetError(errorMsg, "video start: OH_VideoEncoder_Start failed: " +
                           std::to_string(static_cast<int>(result)));
    destroy();
    return false;
  }
  encoderStarted_ = true;

  display_ = reinterpret_cast<EGLDisplay>(SharedEGLDisplay());
  if (display_ == EGL_NO_DISPLAY) {
    SetError(errorMsg, "video start: shared EGL display unavailable");
    destroy();
    return false;
  }
  int32_t opt = OH_NativeWindow_NativeWindowHandleOpt(window_, SET_BUFFER_GEOMETRY,
                                                      encWidth_, encHeight_);
  if (opt != 0) {
    LogWarn("video: SET_BUFFER_GEOMETRY(%dx%d) failed: %d", encWidth_, encHeight_, opt);
  }
  EGLConfig config = ChooseWindowConfig(display_);
  if (config == nullptr) {
    SetError(errorMsg, "video start: eglChooseConfig failed");
    destroy();
    return false;
  }
  encSurface_ = eglCreateWindowSurface(
      display_, config, reinterpret_cast<EGLNativeWindowType>(window_), nullptr);
  if (encSurface_ == EGL_NO_SURFACE) {
    SetError(errorMsg, "video start: eglCreateWindowSurface failed: 0x" +
                           std::to_string(static_cast<unsigned int>(eglGetError())));
    destroy();
    return false;
  }
  EGLint surfaceWidth = 0;
  EGLint surfaceHeight = 0;
  if (eglQuerySurface(display_, encSurface_, EGL_WIDTH, &surfaceWidth) == EGL_TRUE &&
      eglQuerySurface(display_, encSurface_, EGL_HEIGHT, &surfaceHeight) == EGL_TRUE) {
    if (surfaceWidth != encWidth_ || surfaceHeight != encHeight_) {
      LogWarn("video: encoder surface is %dx%d, expected %dx%d", surfaceWidth,
              surfaceHeight, encWidth_, encHeight_);
    }
  } else {
    LogWarn("video: eglQuerySurface failed (egl=0x%04x)",
            static_cast<unsigned int>(eglGetError()));
  }

  started_ = true;
  LogWarn("video: started %dx%d -> %dx%d, bitrate=%lld",
          remoteWidth_, remoteHeight_, encWidth_, encHeight_,
          static_cast<long long>(BitrateForSize(remoteWidth_, remoteHeight_)));
  return true;
}

bool VideoTrackImpl::ensureProgram(bool external, std::string* errorMsg) {
  if (external) {
    if (programExternal_ != 0) return true;
  } else {
    if (program2d_ != 0) return true;
  }
  std::string error;
  GLuint program = BuildProgram(external, external ? &texLocExternal_ : &texLoc2d_,
                                external ? &matLocExternal_ : &matLoc2d_, &error);
  if (program == 0) {
    SetError(errorMsg, "video program: " + error);
    return false;
  }
  if (external) {
    programExternal_ = program;
  } else {
    program2d_ = program;
  }
  if (vbo_ == 0) {
    // Two triangles covering the whole clip space: positions (x, y) and
    // texture coordinates (u, v).
    static const GLfloat kVertices[] = {
        -1.0f, -1.0f, 0.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 1.0f};
    glGenBuffers(1, &vbo_);
    if (vbo_ == 0) {
      SetError(errorMsg, "video program: glGenBuffers failed");
      return false;
    }
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kVertices), kVertices, GL_STATIC_DRAW);
  }
  return true;
}

bool VideoTrackImpl::submit(unsigned texture, bool external, const float* texMatrix16,
                            int frameWidth, int frameHeight, int64_t ptsUs) {
  if (!started_ || codec_ == nullptr || window_ == nullptr ||
      encSurface_ == EGL_NO_SURFACE || display_ == EGL_NO_DISPLAY) {
    return false;
  }
  if (texture == 0) return false;

  // Remember the renderer's current EGL binding so submit() is transparent to
  // the rest of the render thread.
  EGLContext previousContext = eglGetCurrentContext();
  EGLSurface previousDraw = eglGetCurrentSurface(EGL_DRAW);
  EGLSurface previousRead = eglGetCurrentSurface(EGL_READ);
  if (previousContext == EGL_NO_CONTEXT) {
    LogWarn("video submit: no current EGL context");
    return false;
  }
  if (eglMakeCurrent(display_, encSurface_, encSurface_, previousContext) != EGL_TRUE) {
    LogWarn("video submit: eglMakeCurrent(encoder surface) failed (egl=0x%04x)",
            static_cast<unsigned int>(eglGetError()));
    return false;
  }

  auto restoreMakeCurrent = [&]() {
    if (previousContext == EGL_NO_CONTEXT) {
      eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    } else if (eglMakeCurrent(display_, previousDraw, previousRead, previousContext) !=
               EGL_TRUE) {
      LogWarn("video submit: restoring eglMakeCurrent failed (egl=0x%04x)",
              static_cast<unsigned int>(eglGetError()));
    }
  };

  std::string programError;
  if (!ensureProgram(external, &programError)) {
    LogWarn("video submit: %s", programError.c_str());
    restoreMakeCurrent();
    return false;
  }

  // Save only the GL state this draw touches so the renderer's state survives.
  GLint previousViewport[4] = {0, 0, 0, 0};
  glGetIntegerv(GL_VIEWPORT, previousViewport);
  GLint previousScissorBox[4] = {0, 0, 0, 0};
  glGetIntegerv(GL_SCISSOR_BOX, previousScissorBox);
  GLboolean previousScissorTest = glIsEnabled(GL_SCISSOR_TEST);
  GLint previousProgram = 0;
  glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
  GLint previousArrayBuffer = 0;
  glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previousArrayBuffer);
  GLint previousActiveTexture = GL_TEXTURE0;
  glGetIntegerv(GL_ACTIVE_TEXTURE, &previousActiveTexture);
  glActiveTexture(GL_TEXTURE0);
  GLint previousTexture2d = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture2d);
  GLint previousTextureExternal = 0;
  if (external) {
    glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &previousTextureExternal);
  }
  GLint previousAttrib0 = 0;
  GLint previousAttrib1 = 0;
  glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &previousAttrib0);
  glGetVertexAttribiv(1, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &previousAttrib1);
  GLfloat previousClearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  glGetFloatv(GL_COLOR_CLEAR_VALUE, previousClearColor);

  // Contain scaling: the remote frame is centred with black letterbox bars.
  // The remote resolution can change while recording, so the viewport follows
  // the size passed in; <= 0 falls back to the start() dimensions.
  const int effectiveWidth = frameWidth > 0 ? frameWidth : remoteWidth_;
  const int effectiveHeight = frameHeight > 0 ? frameHeight : remoteHeight_;
  int viewportWidth = encWidth_;
  int viewportHeight = encHeight_;
  if (effectiveWidth > 0 && effectiveHeight > 0) {
    const double scaleX = static_cast<double>(encWidth_) / effectiveWidth;
    const double scaleY = static_cast<double>(encHeight_) / effectiveHeight;
    const double scale = scaleX < scaleY ? scaleX : scaleY;
    viewportWidth = static_cast<int>(effectiveWidth * scale + 0.5);
    viewportHeight = static_cast<int>(effectiveHeight * scale + 0.5);
    if (viewportWidth < 1) viewportWidth = 1;
    if (viewportHeight < 1) viewportHeight = 1;
  }
  if (effectiveWidth != loggedFrameWidth_ || effectiveHeight != loggedFrameHeight_) {
    loggedFrameWidth_ = effectiveWidth;
    loggedFrameHeight_ = effectiveHeight;
    LogInfo("video: frame %dx%d -> viewport %dx%d in %dx%d", effectiveWidth,
            effectiveHeight, viewportWidth, viewportHeight, encWidth_, encHeight_);
  }
  const int viewportLeft = (encWidth_ - viewportWidth) / 2;
  const int viewportTop = (encHeight_ - viewportHeight) / 2;

  // texMatrix16 is a column-major 4x4 matrix (raw OH_NativeImage
  // GetTransformMatrixV2 layout, same as render.cxx uploads), so upload it
  // unchanged (GLES does not allow transpose=GL_TRUE).
  GLfloat matrix[16];
  if (texMatrix16 != nullptr) {
    std::memcpy(matrix, texMatrix16, sizeof(matrix));
  } else {
    std::memset(matrix, 0, sizeof(matrix));
    matrix[0] = 1.0f;
    matrix[5] = 1.0f;
    matrix[10] = 1.0f;
    matrix[15] = 1.0f;
  }

  glDisable(GL_SCISSOR_TEST);
  glViewport(0, 0, encWidth_, encHeight_);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glViewport(viewportLeft, viewportTop, viewportWidth, viewportHeight);

  const GLuint program = external ? programExternal_ : program2d_;
  const GLint textureLoc = external ? texLocExternal_ : texLoc2d_;
  const GLint matrixLoc = external ? matLocExternal_ : matLoc2d_;
  glUseProgram(program);
  glActiveTexture(GL_TEXTURE0);
  if (external) {
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
  } else {
    glBindTexture(GL_TEXTURE_2D, texture);
  }
  glUniform1i(textureLoc, 0);
  glUniformMatrix4fv(matrixLoc, 1, GL_FALSE, matrix);
  glBindBuffer(GL_ARRAY_BUFFER, vbo_);
  glEnableVertexAttribArray(0);
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                        reinterpret_cast<const void*>(0));
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                        reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
  glDrawArrays(GL_TRIANGLES, 0, 6);

  // Timestamp the buffer queued to the encoder (SET_UI_TIMESTAMP takes
  // uint64_t nanoseconds; confirmed in native_window/external_window.h).
  const uint64_t timestampNs =
      ptsUs > 0 ? static_cast<uint64_t>(ptsUs) * 1000ULL : 0ULL;
  const int32_t opt =
      OH_NativeWindow_NativeWindowHandleOpt(window_, SET_UI_TIMESTAMP, timestampNs);
  if (opt != 0 && !loggedUiTimestampFailure_) {
    loggedUiTimestampFailure_ = true;
    LogWarn("video: SET_UI_TIMESTAMP failed: %d", opt);
  }

  const EGLBoolean swapped = eglSwapBuffers(display_, encSurface_);
  if (swapped != EGL_TRUE && !loggedSwapFailure_) {
    loggedSwapFailure_ = true;
    LogWarn("video submit: eglSwapBuffers failed (egl=0x%04x)",
            static_cast<unsigned int>(eglGetError()));
  }

  // Restore the renderer's GL state.
  if (previousAttrib0 != 0) {
    glEnableVertexAttribArray(0);
  } else {
    glDisableVertexAttribArray(0);
  }
  if (previousAttrib1 != 0) {
    glEnableVertexAttribArray(1);
  } else {
    glDisableVertexAttribArray(1);
  }
  glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(previousArrayBuffer));
  if (external) {
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, static_cast<GLuint>(previousTextureExternal));
  } else {
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousTexture2d));
  }
  glActiveTexture(static_cast<GLenum>(previousActiveTexture));
  glUseProgram(static_cast<GLuint>(previousProgram));
  glViewport(previousViewport[0], previousViewport[1], previousViewport[2],
             previousViewport[3]);
  glScissor(previousScissorBox[0], previousScissorBox[1], previousScissorBox[2],
            previousScissorBox[3]);
  if (previousScissorTest) {
    glEnable(GL_SCISSOR_TEST);
  } else {
    glDisable(GL_SCISSOR_TEST);
  }
  glClearColor(previousClearColor[0], previousClearColor[1], previousClearColor[2],
               previousClearColor[3]);

  restoreMakeCurrent();
  return swapped == EGL_TRUE;
}

void VideoTrackImpl::endOfStream() {
  if (codec_ == nullptr) return;
  OH_AVErrCode result = OH_VideoEncoder_NotifyEndOfStream(codec_);
  if (result != AV_ERR_OK) {
    LogWarn("video: OH_VideoEncoder_NotifyEndOfStream failed: %d",
            static_cast<int>(result));
  }
}

bool VideoTrackImpl::waitEos(int timeoutMs) {
  std::unique_lock<std::mutex> lock(mutex_);
  auto done = [this]() { return eos_ || error_; };
  if (timeoutMs < 0) {
    cv_.wait(lock, done);
  } else {
    cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), done);
  }
  return eos_ && !error_;
}

void VideoTrackImpl::destroy() {
  if (codec_ != nullptr) {
    if (encoderStarted_) {
      OH_AVErrCode result = OH_VideoEncoder_Stop(codec_);
      if (result != AV_ERR_OK) {
        LogWarn("video: OH_VideoEncoder_Stop failed: %d", static_cast<int>(result));
      }
      encoderStarted_ = false;
    }
    OH_VideoEncoder_Destroy(codec_);
    codec_ = nullptr;
  }
  if (encSurface_ != EGL_NO_SURFACE) {
    eglDestroySurface(display_, encSurface_);
    encSurface_ = EGL_NO_SURFACE;
  }
  if (window_ != nullptr) {
    OH_NativeWindow_DestroyNativeWindow(window_);
    window_ = nullptr;
  }
  destroyPrograms();
  display_ = EGL_NO_DISPLAY;
  started_ = false;
  attached_ = false;
  muxer_ = nullptr;
  trackIndex_ = -1;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    eos_ = false;
    error_ = false;
    errorCode_ = 0;
  }
}

void VideoTrackImpl::destroyPrograms() {
  if (program2d_ == 0 && programExternal_ == 0 && vbo_ == 0) return;
  if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
    // Deleting GL objects needs the owning context current; the render thread
    // owns it. Report and drop the handles rather than touching another
    // thread's context.
    LogWarn("video: no current EGL context; GL program cleanup skipped");
    program2d_ = 0;
    programExternal_ = 0;
    vbo_ = 0;
    return;
  }
  if (vbo_ != 0) {
    glDeleteBuffers(1, &vbo_);
    vbo_ = 0;
  }
  if (program2d_ != 0) {
    glDeleteProgram(program2d_);
    program2d_ = 0;
  }
  if (programExternal_ != 0) {
    glDeleteProgram(programExternal_);
    programExternal_ = 0;
  }
  texLoc2d_ = -1;
  matLoc2d_ = -1;
  texLocExternal_ = -1;
  matLocExternal_ = -1;
}

void VideoTrackImpl::OnError(OH_AVCodec* codec, int32_t errorCode, void* userData) {
  (void)codec;
  VideoTrackImpl* self = static_cast<VideoTrackImpl*>(userData);
  if (self == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(self->mutex_);
    self->error_ = true;
    self->errorCode_ = errorCode;
  }
  LogWarn("video: encoder error code=%d", static_cast<int>(errorCode));
  self->cv_.notify_all();
}

void VideoTrackImpl::OnStreamChanged(OH_AVCodec* codec, OH_AVFormat* format,
                                     void* userData) {
  (void)codec;
  (void)format;
  (void)userData;
}

void VideoTrackImpl::OnNeedInputBuffer(OH_AVCodec* codec, uint32_t index,
                                       OH_AVBuffer* buffer, void* userData) {
  // Surface mode: frames enter through the EGLSurface, not input buffers.
  (void)codec;
  (void)index;
  (void)buffer;
  (void)userData;
}

void VideoTrackImpl::OnNewOutputBuffer(OH_AVCodec* codec, uint32_t index,
                                       OH_AVBuffer* buffer, void* userData) {
  VideoTrackImpl* self = static_cast<VideoTrackImpl*>(userData);
  if (self != nullptr && buffer != nullptr) {
    self->handleOutputBuffer(codec, index, buffer);
  } else if (codec != nullptr) {
    OH_VideoEncoder_FreeOutputBuffer(codec, index);
  }
}

void VideoTrackImpl::handleOutputBuffer(OH_AVCodec* codec, uint32_t index,
                                        OH_AVBuffer* buffer) {
  OH_AVCodecBufferAttr attr;
  std::memset(&attr, 0, sizeof(attr));
  OH_AVErrCode result = OH_AVBuffer_GetBufferAttr(buffer, &attr);
  if (result != AV_ERR_OK) {
    LogWarn("video: OH_AVBuffer_GetBufferAttr failed: %d", static_cast<int>(result));
    OH_VideoEncoder_FreeOutputBuffer(codec, index);
    return;
  }
  if ((attr.flags & AVCODEC_BUFFER_FLAGS_EOS) != 0) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      eos_ = true;
    }
    cv_.notify_all();
    OH_VideoEncoder_FreeOutputBuffer(codec, index);
    return;
  }
  if (attr.size > 0 && muxer_ != nullptr && trackIndex_ >= 0) {
    // The encoder passes the SET_UI_TIMESTAMP nanoseconds through unchanged,
    // so attr.pts is in nanoseconds while the muxer expects microseconds.
    const int64_t ptsUsRaw = attr.pts / 1000;
    if (!haveBasePts_) {
      basePts_ = ptsUsRaw;
      haveBasePts_ = true;
    }
    const int64_t normalized = ptsUsRaw - basePts_;
    int64_t ptsUs = normalized;
    bool fallback = ptsUsRaw < 0;
    if (!fallback && frameCount_ > 0 && normalized <= lastPts_) {
      fallback = true;
    }
    if (fallback) {
      ptsUs = lastPts_ + kFallbackFrameIntervalUs;
      lastPts_ = ptsUs;
      if (!loggedPtsFallback_) {
        loggedPtsFallback_ = true;
        LogWarn("video: encoder pts invalid or non-monotonic; using previous "
                "pts + %lld us (first fallback frame=%lld us)",
                static_cast<long long>(kFallbackFrameIntervalUs),
                static_cast<long long>(ptsUs));
      }
    } else {
      lastPts_ = normalized;
    }
    ++frameCount_;

    OH_AVCodecBufferAttr writeAttr = attr;
    writeAttr.pts = ptsUs;
    OH_AVBuffer_SetBufferAttr(buffer, &writeAttr);
    result = OH_AVMuxer_WriteSampleBuffer(muxer_, static_cast<uint32_t>(trackIndex_),
                                         buffer);
    if (result != AV_ERR_OK && !loggedWriteFailure_) {
      loggedWriteFailure_ = true;
      LogWarn("video: OH_AVMuxer_WriteSampleBuffer failed: %d",
              static_cast<int>(result));
    }
  }
  // The muxer only reads the buffer; it stays owned by the encoder.
  OH_VideoEncoder_FreeOutputBuffer(codec, index);
}

}  // namespace

std::unique_ptr<VideoTrack> makeVideoTrack() {
  return std::unique_ptr<VideoTrack>(new VideoTrackImpl());
}

}  // namespace record
}  // namespace tianguan
