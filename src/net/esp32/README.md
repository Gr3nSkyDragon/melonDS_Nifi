# ESP32 board link (vendored)

The PC side of the VC-Adapter / esp32-uds-bridge board's USB framing, copied unchanged from that repository's `tools/src`
(Gr3nSkyDragon/VC-Adapter, branch `nifi`, at `11576dc`): `uds-esp32.c/.h` (the framing and the board's commands, GPL-3.0-or-later),
`esp32-serial.c/.h` (the serial port, MPL-2.0, from mGBA-LDN; its macOS part was added here, by M4rulli, and is not in VC-Adapter's copy) and `common.h` (a stand-in for mGBA's). The firmware's
`main/uds_wire.h` is the reference for the framing; a change there changes these copies too.

`../ESP32MP.cpp` uses them to host a Nintendo DS multiplayer session for melonDS through the board (its NiFi host mode).
