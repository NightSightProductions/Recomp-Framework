# Shared controller compatibility

GameController-backed Xbox, PlayStation, Switch Pro and MFi extended gamepads occupy
XInput slots 0–3. Windows-facing discovery now uses one identity builder:

- `gamepad.m` snapshots connected controllers under its device lock.
- `gamepad_identity.c` assigns virtual Xbox-compatible product IDs and per-slot
  instance IDs. These represent the framework's XInput mapping, not physical USB IDs.
- `dinput.c` and `wbem.c` consume these identities. WMI DeviceID VID/PID matches the
  DirectInput product GUID, and `IG_` identifies the XInput-backed devices.
- WMI supports `root\cimv2` / `Win32_PNPEntity` enumeration and DeviceID,
  PNPDeviceID, Name and Caption. Each enumeration has its own snapshot/cursor;
  partial batches return `WBEM_S_FALSE` with the actual count.
- `oleaut32.c` owns BSTR allocations, including their byte-length prefix.

Other ports using `recomp.mk` pick this up by rebuilding their runtime and app.
No game-specific instruction patches or Steam DLLs are needed for this discovery
path. This is a compatibility subset, not a complete WMI or DirectInput implementation.
In particular, WMI ExecQuery, DirectInput ANSI string layouts, buffered gamepad
events, force-feedback effects and several device properties still need coverage.

## Verification (2026-12-05)

The original zero-count failure was an ordinary shim fall-through: `RET(v)` sets
`c->rax` but does not return. The shim wrote 1 and then overwrote it with 0.
There was no evidence of a translator memory-ordering fault.

The SKB run with shared identities shows:

1. Empty initial snapshot before macOS delivers the controller connection.
2. Connection notification and a new snapshot containing the DualSense.
3. `Next(20)` returns one object; `Get` returns the virtual DeviceID.
4. Successful, repeated XInputGetState calls for slot 0.

Buttons, axes, physical disconnect/reconnect and gameplay require hands-on
validation. An earlier run (the one-line fall-through fix, before the shared
identity changes) crashed later in translated msvcp110 function `0x162808be8`,
accessing host-function token `0x7ff000000960`; that crash is not diagnosed.

`RT_INPUT_TRACE=1` enables WMI discovery traces.

Standalone regression, from the framework root (choose a writable output path):

```sh
cc -O1 -g -fsanitize=address -Iruntime tests/controller_wbem_test.c \
  runtime/wbem.c runtime/oleaut32.c runtime/gamepad_identity.c -o controller_wbem_test
./controller_wbem_test
```

This exercises batch counts, exhaustion, independent cursors, clone/reset/skip,
empty snapshots, and BSTR ownership without requiring a game or controller.
