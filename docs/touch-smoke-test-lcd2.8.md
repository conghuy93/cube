# Touch Smoke Test Matrix (LCD 2.8)

Target file: main/boards/xiaozhi-ai-iot-vietnam-lcd-2.8/xiaozhi_ai_iot_vietnam_lcd_2.8.cc

## Preconditions
1. Firmware built and flashed from latest source.
2. Board booted to normal UI (not Wi-Fi config screen).
3. SD card inserted with at least 1 audio file and 1 image (for playlist/album tests).
4. If testing walkie mode, friend pairing is already configured.

## Gesture Mapping Under Test
1. Tap: select/confirm/toggle play-pause/open radio list/stop stream depending on current mode.
2. Long press: hide panels or open app menu; in walkie mode toggles talk state.
3. Double tap: close overlays and exit active media apps.
4. Swipe up/down: navigate menu lists; otherwise volume +/-.
5. Swipe left/right: prev/next track or station; otherwise brightness -/+.

## A. Idle Screen
1. Tap once.
Expected: chat state toggles.
2. Long press.
Expected: app menu opens.
3. Double tap.
Expected: no crash, all app modes remain off.
4. Swipe up then down.
Expected: volume popup changes +10 then -10.
5. Swipe right then left.
Expected: brightness notification changes +5 then -5.

## B. App Menu
1. Long press from idle to open app menu.
Expected: app menu visible with highlight.
2. Swipe up/down repeatedly.
Expected: highlighted app item moves.
3. Tap.
Expected: selected app launches.
4. Long press while menu visible.
Expected: menu hides.

## C. Delete Confirm Dialog
1. Trigger delete confirm in playlist/video/album workflow.
2. Tap.
Expected: delete is confirmed and file removed.
3. Re-open delete confirm.
4. Swipe down.
Expected: delete confirm is canceled.

## D. Music Mode
1. Enter music mode and start playback.
2. Tap.
Expected: pause.
3. Tap again.
Expected: resume.
4. Swipe right.
Expected: next track.
5. Swipe left.
Expected: previous track.
6. Double tap.
Expected: exits music mode.

## E. Radio Mode
1. Enter radio mode.
2. Tap.
Expected: station selection panel opens.
3. Swipe up/down.
Expected: station selection moves.
4. Tap.
Expected: selected station starts.
5. Swipe right/left.
Expected: next/previous station.
6. Double tap.
Expected: exits radio mode.

## F. Video/Stream/Playlist/Album Selection Panels
1. Open each panel (video, stream, playlist, album list).
2. Swipe up/down.
Expected: selection moves in the expected direction.
3. Tap.
Expected: confirms selected item (play/start slideshow/etc.).
4. Long press.
Expected: panel closes.

## G. Album Slideshow
1. Start album slideshow.
2. Swipe up.
Expected: next image.
3. Swipe down.
Expected: previous image.
4. Tap.
Expected: slideshow stops and list view returns.
5. Double tap.
Expected: exits slideshow/list overlays.

## H. Walkie Mode (if enabled)
1. Enter walkie mode.
2. Long press.
Expected: status changes to talking/transmitting.
3. Long press again (or release behavior per mode).
Expected: returns to ready state.
4. Double tap.
Expected: exit walkie mode.

## Pass Criteria
1. No hard fault, watchdog reset, or UI freeze during all gestures.
2. Every gesture triggers correct mode-specific action above.
3. Double tap always acts as emergency exit for media/overlays.
4. Volume/brightness fallback actions work when no list/media handler is active.

## Failure Logging Template
- Step:
- Expected:
- Actual:
- Repro rate (x/10):
- Notes (serial log excerpt):
