melonDS_Nifi
============

melonDS with a bridge to a retail Nintendo DS over its local wireless (NiFi), through an ESP32-S3 board on this PC's USB:
melonDS hosts, and the retail DS joins it through the board. Pokemon Gen 4 and Gen 5 trades with a retail DS have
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
Start melonDS.exe with the board plugged in, open Config > Wifi settings, tick "Use an ESP32 board for local wireless" and
press OK (once: it is saved). The board is found by its USB ids; if that fails, type its port (COM5, say) in "Board's port".
Then open the game's wireless room in melonDS, and join it from the retail DS.

While the ESP32 board is on, local multiplayer with other melonDS instances and LAN play are off; untick it to get them back.
It takes effect the next time a game turns on its local wireless.

Optional settings, as environment variables set before starting melonDS.exe:
  MELONDS_NIFI_ESP32        the board's port (COM5), or auto: turns the ESP32 board on whatever the Wifi settings say
  MELONDS_NIFI_ACK          reply (default), optimistic or pessimistic: when the board sends the ACK after a CMD
  MELONDS_NIFI_ACK_DELAY    the ACK's fallback (reply) or its time (the others), in microseconds
  MELONDS_NIFI_QUICK_AUTH   1 (default): the board answers the DS's authentication itself; 0: melonDS does
  MELONDS_NIFI_CHANNEL      1 to 13: the Wi-Fi channel the board uses, whatever melonDS picks. Worth a try if trades drop
  MELONDS_NIFI_TSF          -1 (default): the Gen 5 beacon timing for Gen 5 games only; 0: never
  MELONDS_NIFI_LOG_DIR      where the bridge writes its log and a pcap per session (default: nifi-logs)
