melonDS_Nifi
============

melonDS with a bridge to a retail Nintendo DS over its local wireless (NiFi), through an ESP32-S3 board on this PC's USB, or
(new, untested) a USB Wi-Fi adapter run by ldnd.exe: melonDS hosts, and the retail DS joins it through the board or adapter. Pokemon Gen 4 and Gen 5 trades with a retail DS have
worked; other games are untested.

Source: https://github.com/Gr3nSkyDragon/melonDS_Nifi (branch esp32-nifi), GPLv3 (LICENSE.txt). The board's firmware and the
flasher come from https://github.com/Gr3nSkyDragon/VC-Adapter (firmware/esp32-uds-bridge, tools).


1. Set up the board (again for each release)
--------------------------------------------
Gen 5 needs the firmware in this zip. It is still called 2.1-uds, so flash it even if the board already has a 2.1-uds.

Plug an ESP32-S3 board in by its native USB port and run firmware\uds-esp32-setup.exe:
  - "Build for": 3DS + DS (2.1-uds). The firmware file next to the program is filled in.
  - The 3DS key can stay unticked: melonDS_Nifi needs none (Azahar and PokeUDS, which share this firmware, do).
  - Pick the board and press Start.


2. Run melonDS
--------------
Start melonDS.exe with the board plugged in, open Config > Wifi settings, choose "An ESP32 board" under "Local wireless" and
press OK (once: it is saved). The board is found by its USB ids; if that fails, type its port (COM5, say) in "Board's port".
Then open the game's wireless room in melonDS, and join it from the retail DS.

While a board or adapter is chosen, local multiplayer with other melonDS instances and LAN play are off; choose "Nothing" to
get them back. It takes effect the next time a game turns on its local wireless.


3. Or: a USB Wi-Fi adapter through ldnd.exe (Windows, untested)
---------------------------------------------------------------
The same setup as Azahar-UDS and mGBA-LDN: https://gist.github.com/unlimitedcoder2/af2f09694563c6a6cd3d3e9ec45750bd
  - Only the legacy ldnd.exe 0.0.5 works, not the ldnrs revision.
  - Bind the adapter to WinUSB with Zadig (it is then no longer a Wi-Fi adapter for Windows), then start
      ldnd.exe --usb 0E8D:7610 --firmware linux-firmware-20260622
    with your adapter's USB id and linux-firmware folder, and wait until it says it is ready.
  - In melonDS, Config > Wifi settings: choose "A USB Wi-Fi adapter through ldnd.exe" and press OK.
  - Only one program can use ldnd.exe at a time: close Azahar or mGBA first.
melonDS's room goes out as the adapter's own access point (so the adapter acknowledges the DS's join in hardware), and each
CMD goes out with its MP ACK right behind it. If melonDS cannot reach ldnd.exe it says so and tries again every 3 seconds.

Optional settings, as environment variables set before starting melonDS.exe:
  MELONDS_NIFI_ESP32        the board's port (COM5), or auto: turns the ESP32 board on whatever the Wifi settings say
  MELONDS_NIFI_LDND         1: turns the USB Wi-Fi adapter (ldnd.exe) on whatever the Wifi settings say
  MELONDS_NIFI_LDND_ACK     with the adapter: with-cmd (default), melonds (melonDS's own MP ACK, later) or none
  MELONDS_NIFI_LDND_BEACON  with the adapter: inject sends melonDS's beacons itself, with no access point (and no 802.11 ACKs)
  MELONDS_NIFI_REPLY_TIMEOUT  how many ms melonDS waits for the DS's reply to each CMD (board 30, adapter 15)
  MELONDS_NIFI_ACK          reply (default), optimistic or pessimistic: when the board sends the ACK after a CMD
  MELONDS_NIFI_ACK_DELAY    the ACK's fallback (reply) or its time (the others), in microseconds
  MELONDS_NIFI_QUICK_AUTH   1 (default): the board answers the DS's authentication itself; 0: melonDS does
  MELONDS_NIFI_CHANNEL      1 to 13: the Wi-Fi channel the board uses, whatever melonDS picks. Worth a try if trades drop
  MELONDS_NIFI_TSF          -1 (default): the Gen 5 beacon timing for Gen 5 games only; 0: never
  MELONDS_NIFI_LOG_DIR      where the bridge writes its log and a pcap per session (default: nifi-logs; the adapter's are
                            nifi-usb-*)
