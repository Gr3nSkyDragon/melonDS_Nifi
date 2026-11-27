melonDS_Nifi
============

melonDS with a bridge to a retail Nintendo DS over its local wireless (NiFi), through an ESP32-S3 board on this PC's USB:
melonDS hosts, and the retail DS joins it through the board. So far a Pokemon Gen 4 trade with a retail DS has worked; other
games and generations are untested.

Source: https://github.com/Gr3nSkyDragon/melonDS_Nifi (branch esp32-nifi), GPLv3 (LICENSE.txt). The board's firmware and the
flasher come from https://github.com/Gr3nSkyDragon/VC-Adapter (firmware/esp32-uds-bridge, tools).


1. Set up the board (once)
--------------------------
Plug an ESP32-S3 board in by its native USB port and run firmware\uds-esp32-setup.exe:
  - "Build for": 3DS + DS (2.1-uds). The firmware file next to the program is filled in.
  - The 3DS key can stay unticked: melonDS_Nifi needs none (Azahar and PokeUDS, which share this firmware, do).
  - Pick the board and press Start.


2. Run melonDS
--------------
Start melonDS.exe with the board plugged in. It finds the board by its USB ids; open the game's wireless room in melonDS, and
join it from the retail DS.

Optional settings, as environment variables set before starting melonDS.exe:
  MELONDS_NIFI_ESP32        the board's port (COM5), instead of finding it by its USB ids
  MELONDS_NIFI_ACK          reply (default), optimistic or pessimistic: when the board sends the ACK after a CMD
  MELONDS_NIFI_ACK_DELAY    the ACK's fallback (reply) or its time (the others), in microseconds
  MELONDS_NIFI_QUICK_AUTH   1 (default): the board answers the DS's authentication itself; 0: melonDS does
  MELONDS_NIFI_LOG_DIR      where the bridge writes its log and a pcap per session (default: nifi-logs)
