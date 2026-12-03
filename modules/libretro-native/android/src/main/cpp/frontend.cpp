// Taho libretro frontend: loads one libretro core, runs it on its own thread, paces it by the audio clock and draws it
// with GLES 2 into an Android Surface. One game per process (specs/013-native-libretro-runtime, research R1-R6).
//
// Copyright (C) Taho. This file is free software; you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version. It is combined with GPL-2.0 cores (gambatte, fceumm) and an MPL-2.0 core (mgba).

#include <aaudio/AAudio.h>
#include <errno.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <jni.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define TAG "TahoLibretro"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

// ---- The part of libretro.h this frontend uses (MIT, libretro.h) ----
struct retro_system_info { const char* library_name; const char* library_version; const char* valid_extensions; bool need_fullpath; bool block_extract; };
struct retro_game_geometry { unsigned base_width, base_height, max_width, max_height; float aspect_ratio; };
struct retro_system_timing { double fps; double sample_rate; };
struct retro_system_av_info { retro_game_geometry geometry; retro_system_timing timing; };
struct retro_game_info { const char* path; const void* data; size_t size; const char* meta; };
struct retro_variable { const char* key; const char* value; };
struct retro_log_callback { void (*log)(int level, const char* fmt, ...); };
typedef bool (*retro_environment_t)(unsigned cmd, void* data);
typedef void (*retro_video_refresh_t)(const void* data, unsigned width, unsigned height, size_t pitch);
typedef void (*retro_audio_sample_t)(int16_t left, int16_t right);
typedef size_t (*retro_audio_sample_batch_t)(const int16_t* data, size_t frames);
typedef void (*retro_input_poll_t)(void);
typedef int16_t (*retro_input_state_t)(unsigned port, unsigned device, unsigned index, unsigned id);

constexpr unsigned ENV_GET_CAN_DUPE = 3, ENV_GET_SYSTEM_DIRECTORY = 9, ENV_SET_PIXEL_FORMAT = 10, ENV_SET_INPUT_DESCRIPTORS = 11,
    ENV_GET_VARIABLE = 15, ENV_GET_VARIABLE_UPDATE = 17, ENV_SET_VARIABLES = 16, ENV_GET_LOG_INTERFACE = 27, ENV_GET_SAVE_DIRECTORY = 31,
    ENV_SET_SYSTEM_AV_INFO = 32, ENV_SET_GEOMETRY = 37, ENV_GET_LANGUAGE = 39, ENV_GET_AUDIO_VIDEO_ENABLE = 47,
    ENV_GET_INPUT_BITMASKS = 51, ENV_GET_CORE_OPTIONS_VERSION = 52;
constexpr unsigned MEMORY_SAVE_RAM = 0, DEVICE_JOYPAD = 1, JOYPAD_MASK_ID = 256;
enum PixelFormat { PF_0RGB1555 = 0, PF_XRGB8888 = 1, PF_RGB565 = 2 };

// ---- State ----
struct CoreApi {
  void* lib = nullptr;
  void (*set_environment)(retro_environment_t) = nullptr;
  void (*set_video_refresh)(retro_video_refresh_t) = nullptr;
  void (*set_audio_sample)(retro_audio_sample_t) = nullptr;
  void (*set_audio_sample_batch)(retro_audio_sample_batch_t) = nullptr;
  void (*set_input_poll)(retro_input_poll_t) = nullptr;
  void (*set_input_state)(retro_input_state_t) = nullptr;
  void (*init)() = nullptr;
  void (*deinit)() = nullptr;
  void (*get_system_info)(retro_system_info*) = nullptr;
  void (*get_system_av_info)(retro_system_av_info*) = nullptr;
  bool (*load_game)(const retro_game_info*) = nullptr;
  void (*unload_game)() = nullptr;
  void (*run)() = nullptr;
  void* (*get_memory_data)(unsigned) = nullptr;
  size_t (*get_memory_size)(unsigned) = nullptr;
  // Save states (feature 036). Optional: a core without them just cannot quick save.
  size_t (*serialize_size)() = nullptr;
  bool (*serialize)(void*, size_t) = nullptr;
  bool (*unserialize)(const void*, size_t) = nullptr;
};

struct G {
  CoreApi core;
  JavaVM* vm = nullptr;
  jobject frontend = nullptr;  // global ref to the Kotlin LibretroFrontend, which receives the callbacks
  jmethodID onFirstFrame = nullptr, onHeartbeat = nullptr, onSramChanged = nullptr, onNativeError = nullptr, onStats = nullptr;

  std::string saveDir, sramPath, sramSession;
  std::thread thread;
  bool running = false;

  // Control, guarded by mu.
  std::mutex mu;
  std::condition_variable cv;
  bool paused = false, stop = false;
  ANativeWindow* pendingWindow = nullptr;
  unsigned windowGen = 0, appliedGen = 0;
  unsigned flushReq = 0, flushDone = 0;
  std::string flushPath;
  // A save state or a load, run on the emulation thread like a flush: 1 = save to statePath, 2 = load from it.
  unsigned stateReq = 0, stateDone = 0;
  int stateOp = 0;
  bool stateOk = false;
  std::string statePath;
  std::atomic<int> speed{1};  // 2 while fast-forwarding: the audio stream runs at twice the rate, and game time follows the audio clock
  std::atomic<bool> muted{false};
  std::atomic<int> filter{0}, rotation{0};  // filter 0 = nearest, 1 = linear; rotation in quarter turns
  // Where the picture goes in the surface, as fractions of it (0..1, and beyond for a crop or zoom). GL clips what overflows.
  std::atomic<float> rectX{0.0f}, rectY{0.0f}, rectW{1.0f}, rectH{1.0f};
  std::atomic<uint32_t> margin{0xFF000000u};  // ARGB of the surface around the picture
  std::atomic<bool> redraw{false};  // the display setting changed: draw the last frame again, even while paused
  std::atomic<float> bright{1.0f}, contrast{1.0f};  // feature 040: picture factors, 1 = unchanged (specs/040-graphic-engines research R4)
  // Feature 040: the core options the app set. `pendingOptions` is written by the binder thread under mu; the emulation thread
  // moves it into `options` between frames, so a core only reads variables it was told changed.
  std::map<std::string, std::string> pendingOptions;
  bool optionsDirty = false;
  std::atomic<int> buttons{0};

  // Emulation thread only.
  ANativeWindow* window = nullptr;
  int pixelFormat = PF_RGB565;
  bool videoOn = true;
  double fps = 60, sampleRate = 44100;
  float aspect = 0;
  unsigned baseW = 0, baseH = 0;
  std::map<std::string, std::string> options;
  bool optionsChanged = false;  // reported once through ENV_GET_VARIABLE_UPDATE after the options were replaced
  std::vector<int16_t> audio;
  std::vector<uint8_t> frame;  // last presented frame, tightly packed, for redraws after a surface change
  unsigned frameW = 0, frameH = 0, framePf = PF_RGB565;
  bool firstFrameSent = false;
  long framesRun = 0, framesShown = 0, framesSkipped = 0;
  long long runNs = 0, audioNs = 0, drawNs = 0, audioFrames = 0;  // time spent in retro_run, blocked on audio, drawing; audio frames produced

  // Save RAM bookkeeping (research R6).
  std::vector<uint8_t> lastSaved, candidate;
};
G g;

// ---- JNI helpers ----
JNIEnv* attach() {
  JNIEnv* env = nullptr;
  if (g.vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) g.vm->AttachCurrentThread(&env, nullptr);
  return env;
}
void callVoid(jmethodID m) { if (g.frontend && m) attach()->CallVoidMethod(g.frontend, m); }
void callError(const char* kind, const std::string& message) {
  if (!g.frontend) return;
  JNIEnv* env = attach();
  jstring k = env->NewStringUTF(kind), msg = env->NewStringUTF(message.c_str());
  env->CallVoidMethod(g.frontend, g.onNativeError, k, msg);
  env->DeleteLocalRef(k);
  env->DeleteLocalRef(msg);
}

// ---- Audio (AAudio). Blocking writes pace the emulation thread: game time follows the audio clock. ----
struct Audio {
  AAudioStream* stream = nullptr;
  std::atomic<bool> dead{false};
  bool started = false;
  bool rateChanged = false;  // the core announced a new sample rate (a GBA game can switch to 65536 Hz after boot)
  int appliedSpeed = 1;      // the g.speed the open stream was made for
  int frameFrames = 735;
} audio;

void audioError(AAudioStream*, void*, aaudio_result_t) { audio.dead = true; }

void closeAudio() {
  if (audio.stream) {
    AAudioStream_close(audio.stream);
    audio.stream = nullptr;
  }
  audio.started = false;
}

bool openAudio() {
  closeAudio();
  audio.dead = false;
  AAudioStreamBuilder* b = nullptr;
  if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
  AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
  AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setChannelCount(b, 2);
  // Fast-forward plays the same samples at twice the rate: AAudio converts to the device's, and blocking writes then pace the game at 2x.
  audio.appliedSpeed = g.speed.load();
  AAudioStreamBuilder_setSampleRate(b, static_cast<int32_t>(g.sampleRate) * audio.appliedSpeed);
  AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
  AAudioStreamBuilder_setErrorCallback(b, audioError, nullptr);
  aaudio_result_t r = AAudioStreamBuilder_openStream(b, &audio.stream);
  AAudioStreamBuilder_delete(b);
  if (r != AAUDIO_OK) {
    LOGE("openStream failed: %s", AAudio_convertResultToText(r));
    audio.stream = nullptr;
    return false;
  }
  // About three video frames of audio queued: enough to ride out a slow frame, short enough for input latency.
  int32_t burst = AAudioStream_getFramesPerBurst(audio.stream);
  int32_t want = std::max(burst * 2, audio.frameFrames * 3);
  AAudioStream_setBufferSizeInFrames(audio.stream, std::min(want, AAudioStream_getBufferCapacityInFrames(audio.stream)));
  return true;
}

void setAudioRunning(bool on) {
  if (!audio.stream) return;
  if (on && !audio.started) {
    if (AAudioStream_requestStart(audio.stream) == AAUDIO_OK) audio.started = true;
  } else if (!on && audio.started) {
    AAudioStream_requestPause(audio.stream);
    audio.started = false;
  }
}

// Frames queued but not yet played.
int64_t audioBuffered() {
  if (!audio.stream) return 1 << 30;
  return AAudioStream_getFramesWritten(audio.stream) - AAudioStream_getFramesRead(audio.stream);
}

void writeAudio() {
  const size_t frames = g.audio.size() / 2;
  if (frames == 0) return;
  if (g.muted) std::fill(g.audio.begin(), g.audio.end(), 0);
  if (audio.appliedSpeed != g.speed.load()) audio.rateChanged = true;
  if (audio.dead || audio.rateChanged) {
    audio.rateChanged = false;
    openAudio();
    setAudioRunning(true);
  }
  if (!audio.stream) return;
  const int16_t* p = g.audio.data();
  int32_t left = static_cast<int32_t>(frames);
  while (left > 0) {
    int32_t n = AAudioStream_write(audio.stream, p, left, 50'000'000);
    if (n < 0) { audio.dead = true; break; }
    p += n * 2;
    left -= n;
    if (n == 0) {  // buffer still full after 50 ms: give up the rest if the game was paused or stopped meanwhile
      std::lock_guard<std::mutex> lk(g.mu);
      if (g.stop || g.paused) break;
    }
  }
  g.audio.clear();
}

// ---- Video (EGL + GLES 2) ----
struct Gl {
  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLContext ctx = EGL_NO_CONTEXT;
  EGLSurface surf = EGL_NO_SURFACE;
  GLuint prog = 0, tex = 0;
  GLint uBgr = -1, aPos = -1, aTex = -1, uBright = -1, uContrast = -1;
  unsigned texW = 0, texH = 0, texPf = 99;
  int appliedFilter = -1;
  bool ready = false;
} gl;

GLuint compile(GLenum type, const char* src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, nullptr);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) { char log[512]; glGetShaderInfoLog(s, sizeof log, nullptr, log); LOGE("shader: %s", log); glDeleteShader(s); return 0; }
  return s;
}

void glTeardown() {
  if (gl.dpy != EGL_NO_DISPLAY) {
    eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (gl.surf != EGL_NO_SURFACE) eglDestroySurface(gl.dpy, gl.surf);
    if (gl.ctx != EGL_NO_CONTEXT) eglDestroyContext(gl.dpy, gl.ctx);
    eglTerminate(gl.dpy);
  }
  gl = Gl();
}

bool glInit(ANativeWindow* window) {
  gl.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (gl.dpy == EGL_NO_DISPLAY || !eglInitialize(gl.dpy, nullptr, nullptr)) return false;
  const EGLint cfgAttr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
  EGLConfig cfg;
  EGLint n = 0;
  if (!eglChooseConfig(gl.dpy, cfgAttr, &cfg, 1, &n) || n < 1) return false;
  const EGLint ctxAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  gl.ctx = eglCreateContext(gl.dpy, cfg, EGL_NO_CONTEXT, ctxAttr);
  gl.surf = eglCreateWindowSurface(gl.dpy, cfg, window, nullptr);
  if (gl.ctx == EGL_NO_CONTEXT || gl.surf == EGL_NO_SURFACE || !eglMakeCurrent(gl.dpy, gl.surf, gl.surf, gl.ctx)) return false;
  eglSwapInterval(gl.dpy, 0);  // presenting never blocks emulation; the audio clock does the pacing

  GLuint vs = compile(GL_VERTEX_SHADER, "attribute vec2 aPos; attribute vec2 aTex; varying vec2 vTex; void main(){ gl_Position = vec4(aPos, 0.0, 1.0); vTex = aTex; }");
  GLuint fs = compile(GL_FRAGMENT_SHADER, "precision mediump float; uniform sampler2D uTex; uniform float uBgr; uniform float uBright; uniform float uContrast; varying vec2 vTex;"
                                          "void main(){ vec3 c = texture2D(uTex, vTex).rgb; c = mix(c, c.bgr, uBgr);"
                                          // Feature 040: brightness then contrast about mid grey, the order CSS filters apply them. 1 and 1 change nothing.
                                          " gl_FragColor = vec4(clamp((c * uBright - 0.5) * uContrast + 0.5, 0.0, 1.0), 1.0); }");
  if (!vs || !fs) return false;
  gl.prog = glCreateProgram();
  glAttachShader(gl.prog, vs);
  glAttachShader(gl.prog, fs);
  glLinkProgram(gl.prog);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(gl.prog, GL_LINK_STATUS, &ok);
  if (!ok) return false;
  gl.uBgr = glGetUniformLocation(gl.prog, "uBgr");
  gl.uBright = glGetUniformLocation(gl.prog, "uBright");
  gl.uContrast = glGetUniformLocation(gl.prog, "uContrast");
  gl.aPos = glGetAttribLocation(gl.prog, "aPos");
  gl.aTex = glGetAttribLocation(gl.prog, "aTex");
  glGenTextures(1, &gl.tex);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  gl.ready = true;
  return true;
}

// Screen corners in order TL, TR, BR, BL; each shows image corner (k - rotation) mod 4 (rotation is clockwise quarter turns).
void draw() {
  EGLint w = 0, h = 0;
  eglQuerySurface(gl.dpy, gl.surf, EGL_WIDTH, &w);
  eglQuerySurface(gl.dpy, gl.surf, EGL_HEIGHT, &h);
  glViewport(0, 0, w, h);
  const int filter = g.filter.load();
  if (filter != gl.appliedFilter) {
    glBindTexture(GL_TEXTURE_2D, gl.tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl.appliedFilter = filter;
  }
  // The destination rectangle in clip space (x right, y up), corners TL, TR, BR, BL like the texture coordinates below.
  const float x0 = g.rectX.load() * 2.0f - 1.0f, x1 = (g.rectX.load() + g.rectW.load()) * 2.0f - 1.0f;
  const float y0 = 1.0f - g.rectY.load() * 2.0f, y1 = 1.0f - (g.rectY.load() + g.rectH.load()) * 2.0f;
  const float pos[8] = {x0, y0, x1, y0, x1, y1, x0, y1};
  static const float img[8] = {0, 0, 1, 0, 1, 1, 0, 1};  // image corners TL, TR, BR, BL
  float tex[8];
  const int r = g.rotation.load() & 3;
  for (int k = 0; k < 4; k++) {
    const int c = ((k - r) % 4 + 4) % 4;
    tex[k * 2] = img[c * 2];
    tex[k * 2 + 1] = img[c * 2 + 1];
  }
  // The margins of a picture that does not fill the surface take the colour behind the view, whatever an earlier draw left there.
  const uint32_t m = g.margin.load();
  glClearColor(((m >> 16) & 0xFF) / 255.0f, ((m >> 8) & 0xFF) / 255.0f, (m & 0xFF) / 255.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glUseProgram(gl.prog);
  glUniform1f(gl.uBgr, gl.texPf == PF_XRGB8888 ? 1.0f : 0.0f);
  glUniform1f(gl.uBright, g.bright.load());
  glUniform1f(gl.uContrast, g.contrast.load());
  glBindTexture(GL_TEXTURE_2D, gl.tex);
  glEnableVertexAttribArray(gl.aPos);
  glEnableVertexAttribArray(gl.aTex);
  glVertexAttribPointer(gl.aPos, 2, GL_FLOAT, GL_FALSE, 0, pos);
  glVertexAttribPointer(gl.aTex, 2, GL_FLOAT, GL_FALSE, 0, tex);
  glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
  eglSwapBuffers(gl.dpy, gl.surf);
}

// Uploads the packed frame to the texture and draws it.
void presentPacked() {
  if (!gl.ready || g.frame.empty()) return;
  glBindTexture(GL_TEXTURE_2D, gl.tex);
  const bool rgba = g.framePf == PF_XRGB8888;
  if (gl.texW != g.frameW || gl.texH != g.frameH || gl.texPf != g.framePf) {
    glTexImage2D(GL_TEXTURE_2D, 0, rgba ? GL_RGBA : GL_RGB, g.frameW, g.frameH, 0, rgba ? GL_RGBA : GL_RGB,
                 rgba ? GL_UNSIGNED_BYTE : GL_UNSIGNED_SHORT_5_6_5, g.frame.data());
    gl.texW = g.frameW; gl.texH = g.frameH; gl.texPf = g.framePf;
    gl.appliedFilter = -1;
  } else {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g.frameW, g.frameH, rgba ? GL_RGBA : GL_RGB,
                    rgba ? GL_UNSIGNED_BYTE : GL_UNSIGNED_SHORT_5_6_5, g.frame.data());
  }
  draw();
}

// ---- Core callbacks (all run on the emulation thread inside retro_run) ----
void videoRefresh(const void* data, unsigned width, unsigned height, size_t pitch) {
  if (!data || !g.videoOn || !gl.ready) return;
  const unsigned pf = g.pixelFormat == PF_0RGB1555 ? PF_RGB565 : g.pixelFormat;
  const size_t bpp = g.pixelFormat == PF_XRGB8888 ? 4 : 2;
  g.frame.resize(width * height * bpp);
  const uint8_t* src = static_cast<const uint8_t*>(data);
  uint8_t* dst = g.frame.data();
  for (unsigned y = 0; y < height; y++, src += pitch, dst += width * bpp) {
    if (g.pixelFormat == PF_0RGB1555) {
      const uint16_t* s = reinterpret_cast<const uint16_t*>(src);
      uint16_t* d = reinterpret_cast<uint16_t*>(dst);
      for (unsigned x = 0; x < width; x++) {
        const uint16_t v = s[x];
        d[x] = static_cast<uint16_t>(((v & 0x7C00) << 1) | ((v & 0x03E0) << 1) | ((v >> 4) & 0x20) | (v & 0x1F));
      }
    } else {
      memcpy(dst, src, width * bpp);
    }
  }
  g.frameW = width; g.frameH = height; g.framePf = pf;
  const auto d0 = std::chrono::steady_clock::now();
  presentPacked();
  g.drawNs += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - d0).count();
  g.framesShown++;
  if (!g.firstFrameSent) { g.firstFrameSent = true; callVoid(g.onFirstFrame); }
}
void audioSample(int16_t l, int16_t r) { g.audio.push_back(l); g.audio.push_back(r); }
size_t audioBatch(const int16_t* data, size_t frames) { g.audio.insert(g.audio.end(), data, data + frames * 2); return frames; }
void inputPoll() {}
int16_t inputState(unsigned port, unsigned device, unsigned, unsigned id) {
  if (port != 0 || device != DEVICE_JOYPAD) return 0;
  const int mask = g.buttons.load(std::memory_order_relaxed);
  if (id == JOYPAD_MASK_ID) return static_cast<int16_t>(mask & 0xFFF);
  return id < 12 ? (mask >> id) & 1 : 0;
}
void logCallback(int level, const char* fmt, ...) {
  if (level < 2) return;  // debug and info (mGBA logs every DMA) would cost frame time; warnings and errors only
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  __android_log_print(level >= 3 ? ANDROID_LOG_ERROR : ANDROID_LOG_DEBUG, "TahoCore", "%s", buf);
}
// Core options come from the app (src/lib/coreOptions.ts), at start and whenever the player changes one; every option it does
// not send keeps the core's own default.
bool environment(unsigned cmd, void* data) {
  switch (cmd & 0xFFFF) {
    case ENV_GET_CAN_DUPE: *static_cast<bool*>(data) = true; return true;
    case ENV_GET_SYSTEM_DIRECTORY:
    case ENV_GET_SAVE_DIRECTORY: *static_cast<const char**>(data) = g.saveDir.c_str(); return true;
    case ENV_SET_PIXEL_FORMAT: {
      const int pf = *static_cast<int*>(data);
      if (pf != PF_0RGB1555 && pf != PF_XRGB8888 && pf != PF_RGB565) return false;
      g.pixelFormat = pf;
      return true;
    }
    case ENV_SET_INPUT_DESCRIPTORS:
    case ENV_SET_VARIABLES: return true;
    case ENV_GET_VARIABLE: {
      retro_variable* var = static_cast<retro_variable*>(data);
      if (var->key) {
        const auto found = g.options.find(var->key);
        if (found != g.options.end()) { var->value = found->second.c_str(); return true; }
      }
      var->value = nullptr;
      return false;
    }
    case ENV_GET_VARIABLE_UPDATE: *static_cast<bool*>(data) = g.optionsChanged; g.optionsChanged = false; return true;
    case ENV_GET_LOG_INTERFACE: static_cast<retro_log_callback*>(data)->log = logCallback; return true;
    case ENV_SET_SYSTEM_AV_INFO: {
      const retro_system_av_info* av = static_cast<retro_system_av_info*>(data);
      if (av->timing.fps > 0) g.fps = av->timing.fps;
      if (av->timing.sample_rate > 0 && av->timing.sample_rate != g.sampleRate) {
        g.sampleRate = av->timing.sample_rate;  // the audio clock paces the game: it must run at the core's rate
        audio.frameFrames = static_cast<int>(g.sampleRate / g.fps);
        audio.rateChanged = true;
        LOGI("core sample rate is now %.0f Hz", g.sampleRate);
      }
      return true;
    }
    case ENV_SET_GEOMETRY: return true;
    case ENV_GET_LANGUAGE: *static_cast<unsigned*>(data) = 0; return true;  // English
    case ENV_GET_AUDIO_VIDEO_ENABLE: *static_cast<int*>(data) = g.videoOn ? 3 : 2; return true;  // bit 0 video, bit 1 audio
    case ENV_GET_INPUT_BITMASKS: return true;
    case ENV_GET_CORE_OPTIONS_VERSION: *static_cast<unsigned*>(data) = 0; return true;
    default: return false;  // everything else: the core falls back to its defaults
  }
}

// ---- Save RAM (research R6): stored when it changed and stayed unchanged for one tick, and on flush ----
std::vector<uint8_t> readSaveRam() {
  const size_t size = g.core.get_memory_size(MEMORY_SAVE_RAM);
  const uint8_t* p = static_cast<const uint8_t*>(g.core.get_memory_data(MEMORY_SAVE_RAM));
  return (p && size) ? std::vector<uint8_t>(p, p + size) : std::vector<uint8_t>();
}

// Writes the file whole or not at all: a temp file, flushed to disk, then renamed over the old one.
bool writeAtomic(const std::string& path, const std::vector<uint8_t>& bytes) {
  const std::string tmp = path + ".tmp";
  FILE* f = fopen(tmp.c_str(), "wb");
  if (!f) { callError("storage", std::string("open: ") + strerror(errno)); return false; }
  const bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size() && fflush(f) == 0 && fsync(fileno(f)) == 0;
  const int err = errno;
  fclose(f);
  if (!ok || rename(tmp.c_str(), path.c_str()) != 0) { callError("storage", std::string("write: ") + strerror(ok ? errno : err)); return false; }
  return true;
}

bool writeSession(const std::vector<uint8_t>& bytes) { return writeAtomic(g.sramSession, bytes); }

// Quick save: the whole machine state, to a file the app reads. False when the core has no states or the write failed.
bool doSaveState(const std::string& path) {
  if (!g.core.serialize_size || !g.core.serialize) return false;
  const size_t size = g.core.serialize_size();
  if (size == 0) return false;
  std::vector<uint8_t> state(size);
  return g.core.serialize(state.data(), size) && writeAtomic(path, state);
}

// Quick load: refuses a state of another size, which a core of another build would not accept either.
bool doLoadState(const std::string& path) {
  if (!g.core.serialize_size || !g.core.unserialize) return false;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  const long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  std::vector<uint8_t> state(len > 0 ? static_cast<size_t>(len) : 0);
  const bool read = !state.empty() && fread(state.data(), 1, state.size(), f) == state.size();
  fclose(f);
  if (!read || state.size() != g.core.serialize_size()) return false;
  return g.core.unserialize(state.data(), state.size());
}

void saveTick() {
  std::vector<uint8_t> now = readSaveRam();
  if (now.empty() || now == g.lastSaved) { g.candidate.clear(); return; }
  if (now != g.candidate) { g.candidate = std::move(now); return; }
  if (writeSession(g.candidate)) {
    g.lastSaved = g.candidate;
    if (g.frontend) {
      JNIEnv* env = attach();
      jstring path = env->NewStringUTF(g.sramSession.c_str());
      env->CallVoidMethod(g.frontend, g.onSramChanged, path);
      env->DeleteLocalRef(path);
    }
  }
  g.candidate.clear();
}

// Writes any unsaved change now; returns the session path when a file was written.
std::string doFlush() {
  std::vector<uint8_t> now = readSaveRam();
  if (now.empty() || now == g.lastSaved) return "";
  if (!writeSession(now)) return "";
  g.lastSaved = std::move(now);
  g.candidate.clear();
  return g.sramSession;
}

// ---- The emulation thread ----
void applyWindow() {  // g.mu held
  if (gl.ready || gl.dpy != EGL_NO_DISPLAY) glTeardown();
  if (g.window) { ANativeWindow_release(g.window); g.window = nullptr; }
  g.window = g.pendingWindow;
  g.pendingWindow = nullptr;
  if (g.window && !glInit(g.window)) {
    glTeardown();
    callError("start", "could not create the drawing surface");
  } else if (g.window) {
    presentPacked();  // redraw the last frame on the new surface
  }
}

void emuMain() {
  attach();
  using clock = std::chrono::steady_clock;
  auto lastBeat = clock::now(), lastTick = lastBeat, lastStats = lastBeat, next = lastBeat;
  const auto frameDur = std::chrono::duration<double>(1.0 / g.fps);
  while (true) {
    bool run;
    {
      std::unique_lock<std::mutex> lk(g.mu);
      if (g.stop) break;
      if (g.windowGen != g.appliedGen) {
        applyWindow();
        g.appliedGen = g.windowGen;
        g.cv.notify_all();
      }
      if (g.flushDone != g.flushReq) {
        g.flushPath = doFlush();
        g.flushDone = g.flushReq;
        g.cv.notify_all();
      }
      if (g.stateDone != g.stateReq) {
        g.stateOk = g.stateOp == 1 ? doSaveState(g.statePath) : doLoadState(g.statePath);
        g.stateDone = g.stateReq;
        g.cv.notify_all();
      }
      if (g.optionsDirty) {  // between frames: the core is told by ENV_GET_VARIABLE_UPDATE during the next retro_run
        g.options = std::move(g.pendingOptions);
        g.pendingOptions.clear();
        g.optionsDirty = false;
        g.optionsChanged = true;
      }
      if (g.redraw.exchange(false) && g.window && gl.ready) presentPacked();
      run = !g.paused && g.window && gl.ready;
      if (!run) {
        setAudioRunning(false);
        g.cv.wait_for(lk, std::chrono::milliseconds(250));
      }
    }
    const auto now = clock::now();
    if (now - lastBeat >= std::chrono::seconds(1)) { lastBeat = now; callVoid(g.onHeartbeat); }
    if (!run) { next = clock::now(); continue; }

    setAudioRunning(true);
    // Behind when less than one video frame of audio is queued: skip drawing so the game and its sound stay real-time.
    const bool haveAudio = audio.stream && !audio.dead;
    g.videoOn = !haveAudio || audioBuffered() >= audio.frameFrames;
    const auto t0 = clock::now();
    g.core.run();
    g.runNs += std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - t0).count();
    g.framesRun++;
    if (!g.videoOn) g.framesSkipped++;
    if (haveAudio) {
      const auto a0 = clock::now();
      g.audioFrames += static_cast<long long>(g.audio.size() / 2);
      writeAudio();
      g.audioNs += std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - a0).count();
    } else {  // no audio device: pace by the clock instead
      g.audio.clear();
      next += std::chrono::duration_cast<clock::duration>(frameDur);
      std::this_thread::sleep_until(next);
    }
    if (now - lastTick >= std::chrono::seconds(1)) { lastTick = now; saveTick(); }
    if (now - lastStats >= std::chrono::seconds(10)) {
      lastStats = now;
      if (g.frontend && g.onStats) {
        const int under = audio.stream ? AAudioStream_getXRunCount(audio.stream) : 0;
        attach()->CallVoidMethod(g.frontend, g.onStats, static_cast<jlong>(g.framesRun), static_cast<jlong>(g.framesShown),
                                 static_cast<jlong>(g.framesSkipped), static_cast<jint>(under));
      }
      LOGI("10 s: run %lld ms, audio wait %lld ms, draw %lld ms, audio frames %lld at %.0f Hz, core fps %.2f", g.runNs / 1000000, g.audioNs / 1000000, g.drawNs / 1000000, g.audioFrames, g.sampleRate, g.fps);
      g.runNs = g.audioNs = g.drawNs = g.audioFrames = 0;
      g.framesRun = g.framesShown = g.framesSkipped = 0;
    }
  }
  closeAudio();
  glTeardown();
  std::lock_guard<std::mutex> lk(g.mu);
  if (g.window) { ANativeWindow_release(g.window); g.window = nullptr; }
  g.appliedGen = g.windowGen;
  g.cv.notify_all();
  g.vm->DetachCurrentThread();
}

template <typename T> bool sym(T& out, const char* name) { out = reinterpret_cast<T>(dlsym(g.core.lib, name)); return out != nullptr; }

std::string str(JNIEnv* env, jstring s) {
  if (!s) return "";
  const char* c = env->GetStringUTFChars(s, nullptr);
  std::string out(c);
  env->ReleaseStringUTFChars(s, c);
  return out;
}

}  // namespace

extern "C" {

JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void*) {
  g.vm = vm;
  return JNI_VERSION_1_6;
}

// Returns 0 on success, or -1 start, -2 invalid game, -3 unreadable save, -4 start.
// Reads two parallel Java String arrays (keys, values) into a map.
std::map<std::string, std::string> optionMap(JNIEnv* env, jobjectArray keys, jobjectArray values) {
  std::map<std::string, std::string> out;
  if (!keys || !values) return out;
  const jsize n = std::min(env->GetArrayLength(keys), env->GetArrayLength(values));
  for (jsize i = 0; i < n; i++) {
    jstring k = static_cast<jstring>(env->GetObjectArrayElement(keys, i));
    jstring v = static_cast<jstring>(env->GetObjectArrayElement(values, i));
    out[str(env, k)] = str(env, v);
    env->DeleteLocalRef(k);
    env->DeleteLocalRef(v);
  }
  return out;
}

JNIEXPORT jint JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeStart(JNIEnv* env, jobject thiz, jstring jcore, jstring jrom, jstring jsram, jstring jscratch, jobjectArray jkeys, jobjectArray jvalues) {
  if (g.running) return -4;
  g.options = optionMap(env, jkeys, jvalues);
  const std::string core = str(env, jcore), rom = str(env, jrom), sram = str(env, jsram);
  g.saveDir = str(env, jscratch);
  g.sramSession = g.saveDir + "/sram";
  unlink(g.sramSession.c_str());  // the session file only ever holds this session's saves, never a stale one
  unlink((g.sramSession + ".tmp").c_str());
  g.frontend = env->NewGlobalRef(thiz);
  jclass cls = env->GetObjectClass(thiz);
  g.onFirstFrame = env->GetMethodID(cls, "onFirstFrame", "()V");
  g.onHeartbeat = env->GetMethodID(cls, "onHeartbeat", "()V");
  g.onSramChanged = env->GetMethodID(cls, "onSramChanged", "(Ljava/lang/String;)V");
  g.onNativeError = env->GetMethodID(cls, "onNativeError", "(Ljava/lang/String;Ljava/lang/String;)V");
  g.onStats = env->GetMethodID(cls, "onStats", "(JJJI)V");

  g.core.lib = dlopen(("lib" + core + "_libretro_android.so").c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!g.core.lib) { LOGE("dlopen: %s", dlerror()); return -1; }
  CoreApi& c = g.core;
  if (!(sym(c.set_environment, "retro_set_environment") && sym(c.set_video_refresh, "retro_set_video_refresh") &&
        sym(c.set_audio_sample, "retro_set_audio_sample") && sym(c.set_audio_sample_batch, "retro_set_audio_sample_batch") &&
        sym(c.set_input_poll, "retro_set_input_poll") && sym(c.set_input_state, "retro_set_input_state") && sym(c.init, "retro_init") &&
        sym(c.deinit, "retro_deinit") && sym(c.get_system_info, "retro_get_system_info") && sym(c.get_system_av_info, "retro_get_system_av_info") &&
        sym(c.load_game, "retro_load_game") && sym(c.unload_game, "retro_unload_game") && sym(c.run, "retro_run") &&
        sym(c.get_memory_data, "retro_get_memory_data") && sym(c.get_memory_size, "retro_get_memory_size"))) {
    LOGE("core is missing libretro symbols");
    return -1;
  }

  sym(c.serialize_size, "retro_serialize_size");
  sym(c.serialize, "retro_serialize");
  sym(c.unserialize, "retro_unserialize");
  c.set_environment(environment);
  c.init();
  c.set_video_refresh(videoRefresh);
  c.set_audio_sample(audioSample);
  c.set_audio_sample_batch(audioBatch);
  c.set_input_poll(inputPoll);
  c.set_input_state(inputState);

  retro_system_info info{};
  c.get_system_info(&info);
  std::vector<uint8_t> data;
  FILE* f = fopen(rom.c_str(), "rb");
  if (!f) { LOGE("cannot open game file: %s", strerror(errno)); return -1; }
  fseek(f, 0, SEEK_END);
  const long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  data.resize(len > 0 ? len : 0);
  const bool read = len > 0 && fread(data.data(), 1, data.size(), f) == data.size();
  fclose(f);
  if (!read) return -1;
  retro_game_info game{rom.c_str(), info.need_fullpath ? nullptr : data.data(), info.need_fullpath ? 0 : data.size(), nullptr};
  if (!c.load_game(&game)) return -2;

  retro_system_av_info av{};
  c.get_system_av_info(&av);
  g.fps = av.timing.fps > 0 ? av.timing.fps : 60;
  g.sampleRate = av.timing.sample_rate > 0 ? av.timing.sample_rate : 44100;
  g.baseW = av.geometry.base_width;
  g.baseH = av.geometry.base_height;
  g.aspect = av.geometry.aspect_ratio > 0 ? av.geometry.aspect_ratio : static_cast<float>(g.baseW) / std::max(1u, g.baseH);
  audio.frameFrames = static_cast<int>(g.sampleRate / g.fps);
  openAudio();  // without audio the loop paces by the clock

  // Load the canonical save into save RAM the way RetroArch does: a smaller file fills the start (mGBA's size is only
  // known once it detects the save type); a larger one cannot be this game's save and is left untouched.
  uint8_t* ram = static_cast<uint8_t*>(c.get_memory_data(MEMORY_SAVE_RAM));
  const size_t ramSize = c.get_memory_size(MEMORY_SAVE_RAM);
  if (!sram.empty() && access(sram.c_str(), F_OK) == 0) {
    FILE* s = fopen(sram.c_str(), "rb");
    if (!s) { LOGE("cannot read save: %s", strerror(errno)); return -3; }
    fseek(s, 0, SEEK_END);
    const long slen = ftell(s);
    fseek(s, 0, SEEK_SET);
    if (slen > 0 && ram && ramSize > 0) {
      if (static_cast<size_t>(slen) > ramSize) { fclose(s); LOGE("save is %ld bytes, core save RAM is %zu", slen, ramSize); return -3; }
      const bool ok = fread(ram, 1, slen, s) == static_cast<size_t>(slen);
      fclose(s);
      if (!ok) return -3;
    } else {
      fclose(s);
    }
  }
  g.lastSaved = readSaveRam();
  g.candidate.clear();

  g.stop = false; g.paused = false; g.windowGen = g.appliedGen = 0; g.flushReq = g.flushDone = 0;
  g.firstFrameSent = false; g.framesRun = g.framesShown = g.framesSkipped = 0;
  g.running = true;
  g.thread = std::thread(emuMain);
  return 0;
}

// width, height, aspect ratio of the game's picture.
JNIEXPORT jfloatArray JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeGeometry(JNIEnv* env, jobject) {
  jfloatArray out = env->NewFloatArray(3);
  const jfloat v[3] = {static_cast<jfloat>(g.baseW), static_cast<jfloat>(g.baseH), g.aspect};
  env->SetFloatArrayRegion(out, 0, 3, v);
  return out;
}

// Gives the game a surface to draw on (null detaches). Returns once the emulation thread has released the old one.
JNIEXPORT void JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeSetSurface(JNIEnv* env, jobject, jobject surface) {
  std::unique_lock<std::mutex> lk(g.mu);
  if (!g.running) return;
  if (g.pendingWindow) ANativeWindow_release(g.pendingWindow);
  g.pendingWindow = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
  const unsigned gen = ++g.windowGen;
  g.cv.notify_all();
  g.cv.wait_for(lk, std::chrono::seconds(2), [&] { return g.appliedGen == gen || g.stop || !g.running; });
}

JNIEXPORT void JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeSetDisplay(JNIEnv*, jobject, jint filter, jint rotation, jfloat x, jfloat y, jfloat w, jfloat h, jint margin) {
  g.filter = filter;
  g.rotation = rotation;
  g.rectX = x;
  g.rectY = y;
  g.rectW = w;
  g.rectH = h;
  g.margin = static_cast<uint32_t>(margin);
  g.redraw = true;
  g.cv.notify_all();
}

JNIEXPORT void JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeSetOptions(JNIEnv* env, jobject, jobjectArray jkeys, jobjectArray jvalues) {
  auto options = optionMap(env, jkeys, jvalues);
  std::lock_guard<std::mutex> lk(g.mu);
  g.pendingOptions = std::move(options);
  g.optionsDirty = true;
  g.cv.notify_all();
}

// Feature 040: brightness and contrast factors (1 and 1 = unchanged). A paused game shows the change through a redraw.
JNIEXPORT void JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeSetPicture(JNIEnv*, jobject, jfloat brightness, jfloat contrast) {
  g.bright = brightness;
  g.contrast = contrast;
  g.redraw = true;
  g.cv.notify_all();
}

JNIEXPORT void JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeSetButtons(JNIEnv*, jobject, jint mask) { g.buttons = mask; }
JNIEXPORT void JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeSetMuted(JNIEnv*, jobject, jboolean muted) { g.muted = muted; }

JNIEXPORT void JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeSetPaused(JNIEnv*, jobject, jboolean paused) {
  std::lock_guard<std::mutex> lk(g.mu);
  g.paused = paused;
  g.cv.notify_all();
}

// Stores any unsaved change now. Returns the session file path when one was written, else null.
JNIEXPORT jstring JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeFlushSram(JNIEnv* env, jobject) {
  std::unique_lock<std::mutex> lk(g.mu);
  if (!g.running) return nullptr;
  const unsigned req = ++g.flushReq;
  g.cv.notify_all();
  if (!g.cv.wait_for(lk, std::chrono::seconds(2), [&] { return g.flushDone == req || g.stop; }) || g.flushDone != req || g.flushPath.empty()) return nullptr;
  return env->NewStringUTF(g.flushPath.c_str());
}

// Runs a state save (op 1) or load (op 2) on the emulation thread and waits for it, up to 3 s.
bool stateRequest(int op, const std::string& path) {
  std::unique_lock<std::mutex> lk(g.mu);
  if (!g.running) return false;
  g.stateOp = op;
  g.statePath = path;
  const unsigned req = ++g.stateReq;
  g.cv.notify_all();
  return g.cv.wait_for(lk, std::chrono::seconds(3), [&] { return g.stateDone == req || g.stop; }) && g.stateDone == req && g.stateOk;
}

JNIEXPORT jboolean JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeSaveState(JNIEnv* env, jobject, jstring path) { return stateRequest(1, str(env, path)); }
JNIEXPORT jboolean JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeLoadState(JNIEnv* env, jobject, jstring path) { return stateRequest(2, str(env, path)); }
JNIEXPORT void JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeSetFastForward(JNIEnv*, jobject, jboolean on) { g.speed = on ? 2 : 1; }

JNIEXPORT void JNICALL Java_expo_modules_libretro_LibretroFrontend_nativeStop(JNIEnv* env, jobject) {
  if (!g.running) return;
  {
    std::lock_guard<std::mutex> lk(g.mu);
    g.stop = true;
    g.cv.notify_all();
  }
  if (g.thread.joinable()) g.thread.join();
  g.running = false;
  g.core.unload_game();
  g.core.deinit();
  if (g.frontend) { env->DeleteGlobalRef(g.frontend); g.frontend = nullptr; }
}

}  // extern "C"
