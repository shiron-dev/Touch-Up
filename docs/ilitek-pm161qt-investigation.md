# ILITEK-TP / PM161QT A1 Investigation Notes

Date: 2026-06-15

This document summarizes the full investigation so far for the external
touchscreen setup where macOS recognizes:

- Touch input device: `ILITEK-TP`
- External display: `PM161QT A1`

The same hardware works correctly on Windows, but Touch Up on macOS still
routes touches to the display that currently contains the mouse cursor, even
after configuring the touchscreen mapping as `ILITEK-TP -> PM161QT A1`.

## User-visible Symptom

1. `ILITEK-TP` appears in Touch Up settings.
2. `PM161QT A1` appears as a selectable display.
3. Mapping `ILITEK-TP -> PM161QT A1` can be saved.
4. Touch input is still not applied to the mapped display.
5. Instead, touches behave as if macOS is treating the touchscreen as a normal
   mouse-like pointing device and operating whichever display currently has the
   mouse cursor.

This strongly suggests that Touch Up can see at least part of the HID device,
but macOS is also processing another interface from the same hardware.

## Hardware / IORegistry Findings

USB information from `system_profiler SPUSBDataType`:

- Product: `ILITEK-TP`
- Product ID: `0x0001`
- Vendor ID: `0x222a`
- Manufacturer: `ILITEK`
- Location ID: `0x00100000`

Display information from IORegistry:

- Display name: `PM161QT A1`
- Manufacturer: `ACR`
- Product ID: `4179`
- Native resolution: `1920x1080`

The important HID finding is that `ILITEK-TP` exposes multiple HID interfaces
with the same location ID:

1. Digitizer / touchscreen interface
   - `PrimaryUsagePage = 13`
   - `PrimaryUsage = 4`
   - Reports multitouch contact collections.
   - Touch Up can open and parse this side.

2. Mouse / pointer interface
   - `PrimaryUsagePage = 1`
   - `PrimaryUsage = 2`
   - `RequiresTCCAuthorization = Yes`
   - WindowServer remains attached to this interface.

The second interface is the likely cause of the observed behavior: macOS sees
touches as mouse movement/clicks before or alongside Touch Up's own mapped
event injection.

## UserDefaults / Mapping Findings

The saved Touch Up preference data was inspected with:

```sh
defaults export de.schafe.Touch-Up -
```

The `digitizerConfigs` payload decoded to:

```json
{
  "1048576": {
    "screenID": 5,
    "screenUUID": "9BEE6E5C-E652-40FD-ABEF-950CFB09C075",
    "additionalRotation": 0
  }
}
```

`1048576` is `0x00100000`, matching the `ILITEK-TP` USB location ID. This means
the UI-level mapping is being persisted for the expected device. The failure is
therefore probably below the settings layer: HID routing, permission, or
macOS's own pointer handling.

## Diagnostic Logging Added

Temporary diagnostic logging was added to both the C HID layer and the Objective-C
input manager.

Logged areas include:

- HID manager open / close.
- Matched HID devices and their usage pages/usages.
- Touch contact collection counts.
- Registered touchscreen interfaces.
- Registered auxiliary pointer interfaces.
- Attempts to seize HID interfaces.
- Input Monitoring permission state.
- Touch samples from HID reports.
- Converted Touch Up touch updates.
- Mouse events emitted by Touch Up.
- Connected touchscreen mapping and screen frame.

The log file path was changed from the fixed path:

```text
/tmp/touch-up-hid.log
```

to the app temporary directory:

```text
$TMPDIR/touch-up-hid.log
```

This was done because a signed/sandboxed app may not reliably write to the same
`/tmp` path observed from the shell.

## Important Log Findings

Before the app was rebuilt with the later TMPDIR logging change, the log showed:

```text
input monitoring access=0 raw=1
failed to seize auxiliary HID interface location=0x00100000 result=0xe00002e2
```

Interpretation:

- Input Monitoring permission was not granted.
- `0xe00002e2` corresponds to a not-permitted IOKit result.
- The failure happened while trying to seize the auxiliary mouse/pointer
  interface for `ILITEK-TP`.

This is consistent with IORegistry showing that the mouse interface has:

```text
RequiresTCCAuthorization = Yes
```

and that WindowServer remains attached to it.

## IORegistry Findings After Relaunch

After relaunching the rebuilt app, IORegistry still showed:

- A Touch Up user client attached to the `ILITEK-TP` interfaces.
- `ClientSeized=No`.
- WindowServer still attached to the mouse interface.

That means the code path to open the interface exists, but the process still has
not successfully taken exclusive ownership of the pointer interface.

The two main remaining explanations are:

1. Input Monitoring is still not granted for the exact built app that is running.
2. App Sandbox or signing/TCC identity is preventing the mouse interface from
   being seized even after permission is granted.

## Code Changes Made So Far

### HID parsing improvements

File: `TouchUpCore/HIDInterpreter.c`

Changes:

- Added recursive detection of touch contact collections.
- Added support for nested logical/physical collections.
- Normalized X/Y values using element logical min/max.
- Ignored incomplete touch samples without both X and Y.
- Added fallback contact IDs for hybrid reports.
- Added recursive touch data extraction so the parser can handle deeper HID
  report layouts.
- Included matching for:
  - Digitizer touchscreen
  - Digitizer touchpad
  - Generic Desktop mouse

Reason:

The original parser assumed a flatter HID report structure. `ILITEK-TP` appears
to expose a structure that requires recursive collection walking.

### Auxiliary pointer interface handling

File: `TouchUpCore/HIDInterpreter.c`

Changes:

- Added `HIDAuxiliaryDeviceState`.
- Added detection for the specific `ILITEK-TP` mouse interface:
  - Vendor ID `0x222a`
  - Product ID `0x0001`
  - Usage page `GenericDesktop`
  - Usage `Mouse`
- Registered this interface as a seize-only auxiliary device.
- Added logic to apply the same exclusive access setting to both:
  - the touchscreen digitizer interface
  - the auxiliary mouse interface

Reason:

The digitizer side alone is not enough. macOS continues to process the mouse
interface unless Touch Up can seize or otherwise suppress it.

### Input Monitoring permission support

Files:

- `TouchUpCore/TUCTouchInputManager.h`
- `TouchUpCore/TUCTouchInputManager.m`
- `Touch Up/TouchUp.swift`
- `Touch Up/SettingsView.swift`
- `Touch Up/AppDelegate.swift`
- `Touch Up.xcodeproj/project.pbxproj`

Changes:

- Added `IOHIDCheckAccess(kIOHIDRequestTypeListenEvent)`.
- Added `IOHIDRequestAccess(kIOHIDRequestTypeListenEvent)`.
- Added `isInputMonitoringAccessGranted` to the app model.
- Added an Input Monitoring banner in settings.
- Added a `Grant Input Monitoring Access` button.
- Added automatic attempt to open the Input Monitoring settings pane.
- Added an `Exclusive Touchscreen Access` setting.
- Added `NSInputMonitoringUsageDescription` to the generated Info.plist settings.

Reason:

The ILITEK mouse interface reports `RequiresTCCAuthorization = Yes`, and opening
it with `kIOHIDOptionsTypeSeizeDevice` failed with `kIOReturnNotPermitted`.

### Preference fix

File: `Touch Up/TouchUp.swift`

Change:

- Fixed saving `errorResistance` from key `"$errorResistance"` to
  `"errorResistance"`.

Reason:

This was discovered while editing nearby preferences. It is unrelated to the
ILITEK issue, but the previous key prevented `errorResistance` from being saved
under the key used during loading.

## Build / Signing Notes

The app was rebuilt successfully multiple times with:

```sh
xcodebuild -project Touch\ Up.xcodeproj -scheme Touch\ Up -configuration Debug -destination platform=macOS build
```

`xcodebuild` automatically changed the app target development team from:

```text
X4TGVF799P
```

to:

```text
6QJ34S742T
```

This automatic Team ID change is intentional for the current local build setup.
Do not revert it while continuing this investigation, because it is required for
building in this environment.

## Permission / TCC Notes

Input Monitoring on macOS is tied to the actual app identity. During local
debugging, this can be confusing because TCC may distinguish between:

- a previously installed app in `/Applications`
- the debug build in Xcode DerivedData
- a newly signed build with a changed signing identity or Team ID

If the user grants Input Monitoring to one app path/identity but the running
process is another, `IOHIDCheckAccess` may still report not granted.

Current evidence points to Input Monitoring or sandbox/TCC as the blocker,
because:

- the UI mapping is persisted;
- the HID interfaces are visible;
- the auxiliary mouse interface is identified;
- the seize attempt fails with not-permitted;
- IORegistry still shows WindowServer attached and `ClientSeized=No`.

## Current Hypothesis

The root problem is not the display mapping UI. The likely root problem is that
`ILITEK-TP` exposes a mouse-compatible HID interface in addition to its digitizer
interface. macOS processes that mouse interface directly through WindowServer,
so the active cursor display receives the touch.

Touch Up needs to prevent macOS from consuming that mouse interface. The current
implementation attempts to do that by seizing the auxiliary mouse interface, but
seizing currently fails or does not take effect.

## Remaining Work

1. Confirm the new `$TMPDIR/touch-up-hid.log` path for the signed app.
   Useful places to inspect:

   ```sh
   find /private/var/folders/d5/qrwrmbgs60nb4hjybms87x71mpz3l2/T -maxdepth 2 -name touch-up-hid.log -print
   find ~/Library/Containers/de.schafe.Touch-Up -name touch-up-hid.log -print
   ```

2. Confirm the current value of `IOHIDCheckAccess(kIOHIDRequestTypeListenEvent)`
   from the running signed app.

3. If Input Monitoring is still not granted:
   - remove stale Touch Up entries from System Settings if necessary;
   - grant permission to the exact debug app being launched;
   - restart Touch Up after granting.

4. If Input Monitoring is granted but `IOHIDDeviceOpen(..., kIOHIDOptionsTypeSeizeDevice)`
   still fails:
   - investigate whether App Sandbox prevents seizing HID pointer interfaces;
   - test a non-sandboxed debug build;
   - check whether additional entitlements or a different signing profile are
     required.

5. Re-check IORegistry after permission/sandbox changes:

   Expected success state:

   - Touch Up has seized the `ILITEK-TP` auxiliary mouse interface.
   - WindowServer no longer receives touch-derived mouse events from that
     interface.
   - `ILITEK-TP -> PM161QT A1` mapping controls the PM161QT A1 display
     regardless of where the mouse cursor was before touching.

## Commands Used During Investigation

Representative commands:

```sh
system_profiler SPUSBDataType
ioreg -lw0 -r -c AppleUserUSBHostHIDDevice
ioreg -lw0
defaults export de.schafe.Touch-Up -
xcodebuild -project Touch\ Up.xcodeproj -scheme Touch\ Up -configuration Debug -destination platform=macOS build
killall "Touch Up"
open -n ".../Build/Products/Debug/Touch Up.app"
find /private/var/folders/d5 -name touch-up-hid.log -print
```

## Current State

The code now:

- detects the ILITEK touchscreen interface more robustly;
- detects the ILITEK auxiliary mouse interface;
- attempts to seize both interfaces when Exclusive Touchscreen Access is enabled;
- exposes Input Monitoring state/request flow in the app;
- logs enough diagnostic data to continue narrowing the issue.

The issue is not fully fixed yet. The remaining blocker is proving why the
auxiliary pointer interface is still not successfully seized:

- missing Input Monitoring permission for the exact running app, or
- App Sandbox/signing/TCC restrictions after permission is granted.
