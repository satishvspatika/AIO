AIO9 (ESP32) {VER} SD-card update packages (production build)

Copy the TWO files from ONE folder to the ROOT of the SD card (not inside a folder):
    firmware.bin
    fw_version.txt

Folder                           fw_version.txt       For units
{LIST}

PICK THE FOLDER FOR THE UNIT'S DISPLAY: _NUV for a Nuvoton unit, _MAT for a Matrix unit. The LCD version
ends in -N (Nuvoton) or -M (Matrix). From 7.01 the names start TRGE/TWSE (E: ESP32; up to 6.64 TRG9/TWS9).

HOW THE UNIT TAKES THE CARD DEPENDS ON THE FIRMWARE IT RUNS NOW

A) Unit on 7.01 or later: ONLY FROM THE KEYPAD, never by itself.
   1. Insert the card. Go to the menu field SD FW UPDATE and press SET.
   2. The unit reads the card and shows the firmware on it, e.g. "TRGE-BIH-{VER}-M / SET: INSTALL"
      ("TYPE CHG? SET=OK" when the card is for another station type).
   3. Press SET again within 60 s to install. "SD FW UPDATING.. PROGRESS xx%", then "SD FW SUCCESS!
      REBOOTING...". CLEAR, UP or DOWN leaves the unit as it is.
   Any version can be installed, older ones too (going back is your decision).
   It says why when it will not install: NO SD CARD, NO FIRMWARE.BIN, NOT A FIRMWARE, NOT AIO9 FW,
   OTHER HARDWARE (Nuvoton/Matrix), NAME MISMATCH (fw_version.txt does not name the firmware in
   firmware.bin), ALREADY RUNNING, SLOT DUE SOON (within 3 min of a 15-min slot: try after it),
   OTA RUNNING (an office download is in progress: try later). From 7.04 there is no battery check.
   A card left in the unit does nothing: it no longer undoes an office (OTA) update.

B) Unit on 6.64 or older: AT POWER-ON, by itself (as before).
   Insert the card and power-cycle the unit. It installs the card if the version differs.
   - 6.62 to 6.64 refuse the wrong display ("SD FW REFUSED: OTHER HARDWARE").
   - 6.61 or OLDER do NOT check the display: the wrong folder leaves a dead LCD and keypad (USB reflash).
   - 6.62 to 6.64 may ignore a card they installed once before (e.g. after an office update back to an
     older version). Then update by OTA instead, or use a card with another version.
   After {VER} is in, the card is ignored at power-on (see A). Take it out or delete the two files.

The records and settings are kept: {VER} sees 6.64 (TRG9) and 7.01 or later (TRGE) as the same
station type, and going back keeps them too. Going back to 7.02 or later is safe. BUT going back to 7.01 or older brings back
the phantom rain after every restart (see RELEASE_NOTES_v7.02.md): do not go back except to recover a unit.

NO BATTERY CHECK: from 7.04 the card install never refuses for the battery (it does not use the modem, and
the ESP32 has its own battery). A unit on 7.03 still refuses below 3.5 V when it is known to have the battery
voltage divider: charge it first, or update it by OTA.

CHANGE OF NETWORK (KSNDMC, Bihar, Spatika): from 7.06. The old network's records, unsent ones included, are
deleted at the first start, so that they do not go to the new network's server. The station ID is kept. Let the
unit send its backlog first. An update within the same network keeps all records.
