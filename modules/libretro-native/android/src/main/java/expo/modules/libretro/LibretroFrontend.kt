package expo.modules.libretro

import android.view.Surface

// The JNI face of libtaho_libretro.so (src/main/cpp/frontend.cpp). One game per process. The callbacks below are
// called from the native emulation thread.
class LibretroFrontend(private val sink: Sink) {
  interface Sink {
    fun onFirstFrame()
    fun onHeartbeat()
    fun onSramChanged(path: String)
    fun onError(kind: String, message: String)
    fun onStats(run: Long, shown: Long, skipped: Long, underruns: Int)
  }

  init {
    System.loadLibrary("taho_libretro")
  }

  // 0 on success, -1 start, -2 invalid game, -3 unreadable save, -4 start.
  external fun nativeStart(core: String, romPath: String, sramPath: String?, scratchDir: String, optionKeys: Array<String>, optionValues: Array<String>): Int
  external fun nativeGeometry(): FloatArray // width, height, aspect ratio
  external fun nativeSetSurface(surface: Surface?)
  external fun nativeSetDisplay(filter: Int, rotation: Int, x: Float, y: Float, w: Float, h: Float, margin: Int)
  external fun nativeSetOptions(keys: Array<String>, values: Array<String>)
  external fun nativeSetPicture(brightness: Float, contrast: Float)
  external fun nativeSetButtons(mask: Int)
  external fun nativeSetMuted(muted: Boolean)
  external fun nativeSetPaused(paused: Boolean)
  external fun nativeFlushSram(): String?
  external fun nativeSaveState(path: String): Boolean
  external fun nativeLoadState(path: String): Boolean
  external fun nativeSetFastForward(on: Boolean)
  external fun nativeStop()

  @Suppress("unused") fun onFirstFrame() = sink.onFirstFrame()
  @Suppress("unused") fun onHeartbeat() = sink.onHeartbeat()
  @Suppress("unused") fun onSramChanged(path: String) = sink.onSramChanged(path)
  @Suppress("unused") fun onNativeError(kind: String, message: String) = sink.onError(kind, message)
  @Suppress("unused") fun onStats(run: Long, shown: Long, skipped: Long, underruns: Int) = sink.onStats(run, shown, skipped, underruns)
}
