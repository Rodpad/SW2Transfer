[sw2-notify-lib](https://github.com/ItsNerisma/sw2-notify-lib) by ItsNerisma, from commit 4fe5476
(0.2.0): the popups of the background plugin (plugin/popups.cpp). MIT license, see LICENSE and
THIRD_PARTY_LICENSES.md. Only what the build needs is here. Makefile.plugin says how it is built.

Changed for SW2Transfer (the places say so): in a plugin, one full-screen image instead of two, so that
a popup borrows less memory (src/overlay.c, src/overlay.h, and src/screen.c so that it doesn't blink). The
image is 1920x1080 (10 MB with the workspace), or 1280x720 (4 MB) when that much can't be had (src/image.h,
src/card.c, src/screen.c). It leaves the screen while the screenshot button is pressed, because the console
can't take a screenshot with it there (src/touch.c, src/overlay.c). When pm:dmnt has no
session left, what is on the screen is found through pgl, or else pm:info (src/overlay.c). A game that
is suspended behind HOME no longer appears behind the popup: the console's log of play events (pdm:qry)
tells which of the two is in front, this is followed while a popup is up, and the popup leaves the screen
for a moment when HOME is pressed (src/overlay.c, src/touch.c, src/screen.c).
