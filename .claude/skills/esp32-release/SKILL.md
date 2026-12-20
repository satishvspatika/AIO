---
name: esp32-release
description: Compiles and releases the ESP32 (AIO9) firmware into its release folder, for all or only some configurations, with release notes and zip files (SD card, OTA, factory) ready to attach to an e-mail. Use when asked to build, compile, release, package, re-release or send the ESP32 / AIO9 firmware, to make SD card or OTA files, or to write its release notes. "help" lists every option.
---

# ESP32 (AIO9) firmware release

For the other boards use the `lpc-release` skill. All commands from the `AIO9_5.0` folder:

```
python3 .claude/skills/esp32-release/scripts/release.py help
```

**If the user asks for help or options, run `help` and show its whole output as it is.** Turn what the user asks for into those
options: "only Bihar" is `build bihar`, "send the OTA files too" is `email --with sd,ota`. If it is not clear which version
or types are meant, show `list` and ask.

## Steps

1. **`list`**: the version in the source, what the release folder holds, the commits since the last release. A version that has
   been in the field is never built again under the same number: raise it first (the user decides the number).
   `--replace` is only for a version that stayed on test units.
2. **Test**: `/esp32-test full` must say PASS for this source. The build runs the host tests again itself.
3. **Commit** the source (with the user's yes). `build` refuses uncommitted firmware source.
4. **`build [WHAT]`**. Nothing reaches the release folder unless every file compiled, is of the right type and version, holds the
   office key, and all host tests passed. Files already there for other types stay, and their notes rows say which commit they
   are from. Run it in the background: about 2 minutes for the normal six.
5. **Release notes**: `build` starts them and lists the commits. Write every line marked TODO, then run `notes` again:
   - For the test team and the office, not for programmers: what they will see, in plain words, most important first.
   - Say honestly what ran on a real unit, which unit and type, and what did not. Built is not tested.
   - Faults that were in an earlier release: say what went wrong and from which version it is right.
   - No keys, passwords, phone numbers or server addresses that the team does not need.
   - The table of files is written by the tool. Do not edit it by hand.
6. **`check`** must say OK.
7. **`email [WHAT] [--with sd,ota]`**, if the user wants to send it: a PDF of the notes, one zip per kind with the PDF inside, and
   `EMAIL_....txt` with subject, text and attachment names. With only some types, the notes inside list only those.
   Read the text once and improve it. **Nothing is sent**: give the user the full paths; they send it.
8. **Report**: the folder, version and commit, the types with CRC32, the zip files with sizes, what was not tested on a unit.

## Where things go

```
Antigravity/RELEASE/AIO9/v<version>/
  OTA/AIO9_v<version>_<TYPE>_<NUV|MAT>.bin            for the office page
  SD_CARD/SD_v<version>_<TYPE>_<NUV|MAT>/             firmware.bin and fw_version.txt, for the root of the card
  FACTORY_USB/<TYPE>_<NUV|MAT>/                       new boards by USB
  RELEASE_NOTES_v<version>.md, .pdf; EMAIL_....txt; SHA256SUMS.txt; BUILD_INFO.json (commit and time of each file)
Antigravity/RELEASE/AIO9/AIO9_v<version>[_<TYPE>]_SD_CARD.zip, _OTA.zip, _FACTORY_USB.zip     to attach
```

- The wrong display version leaves a unit with a dead screen on old firmware: name the display in every message.
- 4 MB and 16 MB boards: `--flash 4`, `--flash 16`. Their files end in `_4mb`, `_16mb`.
- Release settings (debug log off, 0.5 mm, 2 wind pulses a turn ...) come from `update_config` in `build_all_configs.py`. This tool
  replaces running that script or `create_release.sh`, which use an older folder layout.
- A new station type: one line in `TYPES` at the top of `release.py`.


## Not without the user's yes

Commit, push, a new version number, `--replace`, uploading to the office page, setting an update for any station, sending
an e-mail. The files hold keys: they go to the user's own team only, never to a public place or into git.
