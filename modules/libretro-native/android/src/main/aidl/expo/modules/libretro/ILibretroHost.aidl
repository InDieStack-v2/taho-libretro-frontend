package expo.modules.libretro;

import android.view.Surface;
import expo.modules.libretro.ILibretroClient;

// Calls from the app to the game process (:libretro). One game per process.
interface ILibretroHost {
  // The game process's pid, so the app can kill it when it no longer answers.
  int pid();
  // Loads the core and the game. Returns null on success, else "kind:message" (kind: start, invalid, save).
  // optionKeys/optionValues: the core options the app sets (feature 040; src/lib/coreOptions.ts), read by the core as it loads.
  String start(String core, String romPath, String sramPath, String scratchDir, in String[] optionKeys, in String[] optionValues, ILibretroClient client);
  // Returns once the old surface is released. null detaches.
  void setSurface(in Surface surface);
  oneway void setButtons(int mask);
  // rect: where the picture goes, as fractions of the view (x, y, w, h); it may extend past the view.
  oneway void setDisplay(int filter, int rotation, float x, float y, float w, float h, int margin);
  // Replaces the core options; the core is told once, between frames.
  oneway void setOptions(in String[] keys, in String[] values);
  // Brightness and contrast factors (feature 040), 1 and 1 = unchanged.
  oneway void setPicture(float brightness, float contrast);
  oneway void setPaused(boolean paused);
  oneway void setMuted(boolean muted);
  // Stores any unsaved change now. Returns the session file path when one was written, else null.
  String flushSram();
  // Quick save and quick load (feature 036): the whole machine state, to or from a file the app owns. True when it worked.
  boolean saveState(String path);
  boolean loadState(String path);
  // Runs the game at 2x with its sound sped up to match.
  oneway void setFastForward(boolean on);
  // Ends the process.
  oneway void stop();
}
