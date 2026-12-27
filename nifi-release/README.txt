melonDS_Nifi
============

melonDS with a bridge to a retail Nintendo DS over its local wireless (NiFi), through an ESP32-S3 board on this computer's
USB (Windows and macOS), or a USB Wi-Fi adapter run by ldnd.exe (Windows, legacy/experimental). melonDS hosts, and
the retail DS (or a 3DS playing a DS game) joins it. Pokemon Gen 4 and Gen 5 trades with a retail DS have worked; other games
are untested.

WHO TALKS TO WHOM in the Union Room matters, and it depends on the game: see 3.

Source: https://github.com/Gr3nSkyDragon/melonDS_Nifi (branch esp32-nifi), GPLv3 (LICENSE.txt). The board's firmware and the
flasher come from https://github.com/Gr3nSkyDragon/VC-Adapter (firmware/esp32-uds-bridge, tools).


1. Set up the board (once)
--------------------------
Gen 5 needs the firmware that melonDS_Nifi v0.0.3 and later come with. Older ones are called 2.1-uds too, so if you are not sure
which one the board has, flash it.

Windows: plug an ESP32-S3 board in by its native USB port and run firmware\uds-esp32-setup.exe:
  - "Build for": 3DS + DS (2.1-uds). The firmware file next to the program is filled in.
  - The 3DS key can stay unticked: melonDS_Nifi needs none (Azahar and PokeUDS, which share this firmware, do).
  - Pick the board and press Start.

macOS: the setup program is for Windows only. With Homebrew, in Terminal, from this folder:
      brew install esptool
      esptool --chip esp32s3 write-flash 0x0 firmware/esp32-uds-bridge-2.1-uds-esp32s3.bin


2. Run melonDS
--------------
Start melonDS with the board plugged in, open Config > Wifi settings, choose "An ESP32 board" under "Local wireless" and
press OK (once: it is saved). The board is found by its USB ids; if that fails, type its port in "Board's port"
(COM5, say, or /dev/cu.usbmodem101 on a Mac).

macOS: the app is not signed by a registered developer, so macOS refuses to open it at first. In Terminal, from this folder:
      xattr -dr com.apple.quarantine melonDS.app
The Mac trades so far were made on an Apple silicon Mac, with a longer reply timeout and channel 1. To start melonDS that way:
      MELONDS_NIFI_REPLY_TIMEOUT=60 MELONDS_NIFI_CHANNEL=1 ./melonDS.app/Contents/MacOS/melonDS

While a board or adapter is chosen, local multiplayer with other melonDS instances and LAN play are off; choose "Nothing" to
get them back. It takes effect the next time a game turns on its local wireless.


3. Trade: who has to talk to whom
---------------------------------
melonDS_Nifi can only host the link with a retail DS, never join one: a DS that joins has to answer its host within
microseconds, which is too fast for a computer behind a USB board or adapter. Which player ends up hosting is up to the game,
and Gen 4 and Gen 5 do it the opposite way round:

  Gen 4 (Diamond, Pearl, Platinum, HeartGold, SoulSilver): the retail DS MUST talk to melonDS.
      The player who is talked to hosts. Go into the Union Room on both, wait in melonDS, and on the retail DS walk up to
      melonDS's trainer and talk to them.

  Gen 5 (Black, White, Black 2, White 2): melonDS MUST talk to the retail DS.
      The player who walks up hosts. Go into the Union Room on both, wait on the retail DS, and in melonDS walk up to the retail
      DS's trainer and talk to them. The request shows up on the DS: say yes.

The other way round, the request times out or ends in a communication error.


4. Or: a USB Wi-Fi adapter through ldnd.exe (Windows, legacy/experimental)
--------------------------------------------------------------------------
ldnd.exe 0.0.5:  https://github.com/unlimitedcoder2/ldnd/releases/tag/0.0.5
Setup guide (the adapter part, as for Azahar-UDS):  https://gist.github.com/unlimitedcoder2/af2f09694563c6a6cd3d3e9ec45750bd
  - Only the legacy ldnd.exe 0.0.5 works, not the ldnrs revision.
  - Bind the adapter to WinUSB with Zadig (it is then no longer a Wi-Fi adapter for Windows), then start
      ldnd.exe --usb 0E8D:7610 --firmware linux-firmware-20260622
    with your adapter's USB id and linux-firmware folder, and wait until it says it is ready.
  - In melonDS, Config > Wifi settings: choose "A USB Wi-Fi adapter through ldnd.exe" and press OK.
  - Only one program can use ldnd.exe at a time: close Azahar or mGBA first.
  - The retail DS has to join melonDS, as with the board: in a Gen 4 Union Room, talk to melonDS from the DS.
The adapter runs an access point on channel 7 for as long as melonDS plays (so it acknowledges the DS's join in hardware), which
carries melonDS's room whenever the game hosts, whatever channel the game thinks it is on. Each
CMD goes out with its MP ACK right behind it. If melonDS cannot reach ldnd.exe it says so and tries again every 3 seconds.


5. Optional settings
--------------------
Environment variables, set before starting melonDS:
  MELONDS_NIFI_ESP32        the board's port (COM5, /dev/cu.usbmodem101), or auto: turns the ESP32 board on whatever the Wifi settings say
  MELONDS_NIFI_LDND         1: turns the USB Wi-Fi adapter (ldnd.exe) on whatever the Wifi settings say
  MELONDS_NIFI_LDND_ACK     with the adapter: with-cmd (default), melonds (melonDS's own MP ACK, later) or none
  MELONDS_NIFI_LDND_BEACON  with the adapter: inject sends melonDS's beacons itself, with no access point (and no 802.11 ACKs).
                            Leave it unset: Realtek adapters send and hear nothing that way
  MELONDS_NIFI_REPLY_TIMEOUT  how many ms melonDS waits for the DS's reply to each CMD (board 30, adapter 15)
  MELONDS_NIFI_ACK          reply (default), optimistic or pessimistic: when the board sends the ACK after a CMD
  MELONDS_NIFI_ACK_DELAY    the ACK's fallback (reply) or its time (the others), in microseconds
  MELONDS_NIFI_QUICK_AUTH   1 (default): the board answers the DS's authentication itself; 0: melonDS does
  MELONDS_NIFI_CHANNEL      1 to 13: the Wi-Fi channel the board uses, whatever melonDS picks. Worth a try if trades drop.
                            The adapter's is 7 unless this says 1 (most adapters refuse 13)
  MELONDS_NIFI_TSF          -1 (default): the Gen 5 beacon timing for Gen 5 games only; 0: never
  MELONDS_NIFI_LOG_DIR      where the bridge writes its log and a pcap per session (default: nifi-logs; the adapter's are
                            nifi-usb-*)
