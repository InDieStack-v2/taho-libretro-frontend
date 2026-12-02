package expo.modules.libretro;

// Calls from the game process (:libretro) to the app.
interface ILibretroClient {
  oneway void onStarted(int width, int height, float aspect);
  oneway void onFirstFrame();
  oneway void onHeartbeat();
  oneway void onSramChanged(String path);
  oneway void onError(String kind, String message);
}
