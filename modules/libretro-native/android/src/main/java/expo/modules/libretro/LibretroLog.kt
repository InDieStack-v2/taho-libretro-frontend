package expo.modules.libretro

import android.content.Context
import android.util.Log
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

// Diagnostics for a developer reading a report (FR-019): logcat tag TahoLibretro plus a ring file the app can read back.
// Only states, errors and timings: never game bytes or save data.
object LibretroLog {
  private const val TAG = "TahoLibretro"
  private const val MAX_BYTES = 256 * 1024
  private const val KEEP_BYTES = 128 * 1024
  @Volatile private var file: File? = null

  // Both the app process and the game process write; each initialises with its own context.
  fun init(context: Context) {
    file = File(context.filesDir, "libretro/log.txt")
  }

  @Synchronized
  fun log(message: String, error: Throwable? = null) {
    if (error != null) Log.e(TAG, message, error) else Log.i(TAG, message)
    val target = file ?: return
    runCatching {
      target.parentFile?.mkdirs()
      if (target.length() > MAX_BYTES) target.writeBytes(target.readBytes().takeLast(KEEP_BYTES).toByteArray())
      val time = SimpleDateFormat("MM-dd HH:mm:ss.SSS", Locale.US).format(Date())
      target.appendText("$time [${android.os.Process.myPid()}] $message${error?.let { "\n" + Log.getStackTraceString(it) } ?: ""}\n")
    }
  }

  fun read(context: Context): String = runCatching { File(context.filesDir, "libretro/log.txt").readText() }.getOrDefault("")
}
