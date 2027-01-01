// Popups over the game or the HOME Menu while files are transferred, drawn by
// sw2-notify-lib (third_party/sw2-notify-lib). All of it runs on the plugin's
// main loop, except the drawing, which the library does on its own thread.
//
// One card stays on the screen until the queue ends, updated every second, and
// then shows the result for a few seconds. Touching it takes it away until the
// result. An empty file /switch/sw2transfer/plugin-no-popups turns them off.
//
// Memory: the library borrows 4 MB from the console while a popup is on the
// screen and gives it back; without it, there is just no popup.
#pragma once

namespace popups {
void tick();   // from the main loop, about once a second while something runs (more often is fine)
void hide();   // the console goes to sleep, or the app takes over: takes the popup away. Doesn't wait
void stop();   // before leave(): the library's thread and its display must be gone by then. Waits
}
