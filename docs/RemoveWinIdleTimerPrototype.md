# Prototype: remove `CWinIdleTimer`

This branch explores the question raised by [CrystalP on PR #31097](https://github.com/xbmc/xbmc/pull/31097#discussion_r4858091351): whether Kodi needs `CWinIdleTimer` at all, given that its Windows implementation periodically calls `SetThreadExecutionState` while Kodi's own screen-saver and DPMS timers are running.

This is a behavior prototype for review, not a claim that the resulting policy is final. In particular, it has not been exercised on a Modern Standby device.

## What the prototype changes

- Makes Kodi's idle and screen-saver clocks plain `CStopWatch` instances on every platform. Their timer resets no longer call OS power APIs.
- Moves persistent keep-awake handling behind `IPowerSyscall`, removing the Windows-only call from shared `ApplicationPowerHandling` code.
- On desktop Windows, uses a persistent power request for activity Kodi deliberately treats as active. It requests both system and display availability, replacing repeated timer pulses.
- On Windows Store, uses a persistent `DisplayRequest` for the same activity set.
- Keeps event-driven system idle resets for explicit input (including remote/event-server/JSON-RPC input), but resets only the system idle timer. It does not require the display to stay on.
- Treats an active, unpaused slideshow as active work. A minimized/hidden Kodi window by itself no longer periodically resets Windows' idle timers.
- Releases the Windows keep-awake request when Modern Standby turns the display off and prevents the ordinary activity check from immediately restoring it. The existing playback store/restore flow is otherwise unchanged.

The request is driven by Kodi's existing `haveIdleActivity` decision (unpaused video, audio when `screensaver.disableforaudio` is enabled, and screensaver inhibit), plus active slideshow playback. It is not driven by ordinary stopwatch resets.

## Expected case behavior

| Scenario | Prototype behavior |
| --- | --- |
| Unpaused video, display on | Persistent system+display request stays active. The display and system remain available, as intended during video playback, without periodic pulses. |
| Paused video | No keep-awake request. Kodi's own screen-saver/DPMS timers proceed; Windows is no longer held awake by periodic resets. |
| Music, `screensaver.disableforaudio` enabled, display on | Persistent request stays active, matching the current intent to keep the display available while audio suppresses Kodi's screen saver. |
| Music, `screensaver.disableforaudio` disabled, display on | No request. Kodi's screen saver and DPMS can run normally. |
| Music while Kodi DPMS is already active | Request is released. Audio can continue, and Windows may enter sleep according to its normal policy. |
| Active, unpaused slideshow | Persistent request stays active. The slideshow is recognized directly rather than relying on per-frame resets. |
| Add-on inhibits Kodi's screen saver | Persistent request stays active while the inhibit is in effect. This preserves the current intent but also means that this inhibit can prevent automatic system sleep. |
| Kodi minimized/hidden, no active media or inhibit | No request and no periodic reset. Windows may turn off the display or sleep. This is an intentional behavior change from the current per-frame timer pulses. |
| Remote, EventServer or JSON-RPC input | An event-driven `ES_SYSTEM_REQUIRED` reset refreshes system idle time without requiring the display. Kodi still resets its own timers. |
| Kodi DPMS / manual display-off | The shared activity check clears the request while DPMS is active. The Modern Standby display-state handler continues to ignore Kodi's own DPMS transition. |
| Modern Standby display-off | The request is released and is not reasserted during the Screen Off phase. No timer pulses remain to abort that phase. Current code still stores and stops playback on this transition. |
| Explicit user sleep | Windows' user-initiated sleep is expected to override the request. The request is reset on resume and reevaluated by Kodi afterward. |

## Benefits

- Separates Kodi's own elapsed-time bookkeeping from operating-system power policy.
- Removes the repeated Windows idle-timer resets that can interrupt Modern Standby, including while a slideshow is advancing or a screen-saver inhibit is active.
- Makes keep-awake intent explicit and centralized behind the platform power interface.
- Avoids asking Windows to keep the display on solely because Kodi's UI is hidden.

## Tradeoffs and questions for review

- A persistent system+display request is not identical to periodically resetting both Windows timers. It deliberately keeps the system awake for active video, audio-with-screen-saver-disabled, slideshow, and screen-saver-inhibit states; confirm those are the right policy boundaries.
- Minimized Kodi can now allow Windows idle/display timeouts even though Kodi itself suppresses its screen-saver timer while not rendering. Confirm that is preferable to the existing behavior.
- The Windows Store implementation queues `DisplayRequest` changes through the CoreWindow dispatcher and has not been built or tested in this prototype's desktop build.
- Event-driven `ES_SYSTEM_REQUIRED` resets are system-only and are not a guarantee that every remote-control path wakes or refreshes the display. Verify input paths that are expected to affect OS idle behavior.
- On Modern Standby, the current branch stops any playback when the console display turns off. This prototype does not change that policy; music-specific keep-playing-with-screen-off behavior would be a separate design decision.
- Hardware testing is still needed for normal video, paused video, both music setting states, active slideshow, add-on inhibit, minimized Kodi, Kodi DPMS, Modern Standby Screen Off/On, and explicit sleep/wake.

## Validation performed

- Windows desktop `kodi` target builds successfully with this prototype.
- No interactive Modern Standby hardware test has been performed.
