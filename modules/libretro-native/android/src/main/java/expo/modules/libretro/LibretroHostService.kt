package expo.modules.libretro

import android.app.Service
import android.content.Intent
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.os.IBinder
import android.os.Process
import android.view.Surface

// The game process (:libretro): loads one core for one visit. The app kills the process when the visit ends, so a core's
// global state never leaks into the next game.
class LibretroHostService : Service() {
  private var frontend: LibretroFrontend? = null
  private var client: ILibretroClient? = null
  private var appPaused = false
  private var focusLost = false
  private var focusRequest: AudioFocusRequest? = null
  private var startedAt = 0L

  private fun applyPause() { frontend?.nativeSetPaused(appPaused || focusLost) }

  // Another app or a call took the audio: pause like backgrounding. Ducking keeps playing.
  private fun requestAudioFocus() {
    val manager = getSystemService(AudioManager::class.java) ?: return
    val request = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
      .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_GAME).setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
      .setOnAudioFocusChangeListener { change ->
        focusLost = change == AudioManager.AUDIOFOCUS_LOSS || change == AudioManager.AUDIOFOCUS_LOSS_TRANSIENT
        applyPause()
      }
      .build()
    focusRequest = request
    manager.requestAudioFocus(request)
  }

  private val sink = object : LibretroFrontend.Sink {
    override fun onFirstFrame() {
      LibretroLog.log("first frame ${android.os.SystemClock.elapsedRealtime() - startedAt} ms after the game started")
      runCatching { client?.onFirstFrame() }
    }
    override fun onHeartbeat() { runCatching { client?.onHeartbeat() } }
    override fun onSramChanged(path: String) { runCatching { client?.onSramChanged(path) } }
    override fun onError(kind: String, message: String) {
      LibretroLog.log("error $kind: $message")
      runCatching { client?.onError(kind, message) }
    }
    override fun onStats(run: Long, shown: Long, skipped: Long, underruns: Int) {
      LibretroLog.log("10 s: ran $run, drew $shown, skipped $skipped, audio underruns $underruns")
    }
  }

  private val binder = object : ILibretroHost.Stub() {
    override fun pid(): Int = Process.myPid()

    override fun start(core: String, romPath: String, sramPath: String?, scratchDir: String, optionKeys: Array<String>, optionValues: Array<String>, client: ILibretroClient): String? {
      LibretroLog.init(this@LibretroHostService)
      if (frontend != null) return "start:a game is already running in this process"
      this@LibretroHostService.client = client
      java.io.File(scratchDir).mkdirs()
      val started = LibretroFrontend(sink)
      frontend = started
      LibretroLog.log("start $core")
      startedAt = android.os.SystemClock.elapsedRealtime()
      val code = started.nativeStart(core, romPath, sramPath, scratchDir, optionKeys, optionValues)
      if (code != 0) {
        val failure = when (code) {
          -2 -> "invalid:the core rejected the game file"
          -3 -> "save:the saved progress could not be read"
          else -> "start:the core could not be started"
        }
        LibretroLog.log("start failed: $failure")
        return failure
      }
      val (width, height, aspect) = started.nativeGeometry().let { Triple(it[0].toInt(), it[1].toInt(), it[2]) }
      requestAudioFocus()
      client.onStarted(width, height, aspect)
      return null
    }

    override fun setSurface(surface: Surface?) { frontend?.nativeSetSurface(surface) }
    override fun setButtons(mask: Int) { frontend?.nativeSetButtons(mask) }
    override fun setDisplay(filter: Int, rotation: Int, x: Float, y: Float, w: Float, h: Float, margin: Int) { frontend?.nativeSetDisplay(filter, rotation, x, y, w, h, margin) }
    override fun setOptions(keys: Array<String>, values: Array<String>) { frontend?.nativeSetOptions(keys, values) }
    override fun setPicture(brightness: Float, contrast: Float) { frontend?.nativeSetPicture(brightness, contrast) }
    override fun setMuted(muted: Boolean) { frontend?.nativeSetMuted(muted) }
    override fun setPaused(paused: Boolean) {
      appPaused = paused
      applyPause()
    }
    override fun flushSram(): String? = frontend?.nativeFlushSram()
    override fun saveState(path: String): Boolean = frontend?.nativeSaveState(path) ?: false
    override fun loadState(path: String): Boolean = frontend?.nativeLoadState(path) ?: false
    override fun setFastForward(on: Boolean) { frontend?.nativeSetFastForward(on) }
    override fun stop() {
      val running = frontend
      if (running != null) {
        val stopper = Thread { runCatching { running.nativeStop() } }
        stopper.start()
        stopper.join(1000) // a core that does not stop is killed with the process
      }
      Process.killProcess(Process.myPid())
    }
  }

  override fun onBind(intent: Intent?): IBinder = binder

  override fun onDestroy() {
    focusRequest?.let { getSystemService(AudioManager::class.java)?.abandonAudioFocusRequest(it) }
    super.onDestroy()
  }
}
