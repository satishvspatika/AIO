#!/usr/bin/env python3
"""ESP32 (AIO9) releases: build, pack, check, bundle for e-mail.    release.py help"""
import concurrent.futures, contextlib, importlib.util, io, os, re, shutil, sys
sys.dont_write_bytecode = True
from relkit import *

P = os.path.realpath(os.path.join(HERE, "../../../.."))
ASSETS = os.path.join(HERE, "../assets")
WORK = os.path.join(P, "bench/work/release"); KEEP = os.path.join(P, "bench/work/replaced")
ACLI = os.environ.get("ACLI", os.path.expanduser("~/aio9_toolchain/acli"))
CFG_H = os.path.join(P, "user_config.h")
# name: (SYSTEM, UNIT_CFG, displays, start of the name on the LCD, OTA type on the office page, for)
TYPES = {
    "KSNDMC_TRG":    (0, "KSNDMC_TRG",   ("NUV", "MAT"), "TRGE-DMC",   {"NUV": 10, "MAT": 11}, "KSNDMC rain gauge"),
    "BIHAR_TRG":     (0, "BIHAR_TRG",    ("NUV", "MAT"), "TRGE-BIH",   {"NUV": 12, "MAT": 13}, "Bihar rain gauge"),
    "KSNDMC_TWS":    (1, "KSNDMC_TWS",   ("NUV", "MAT"), "TWSE-DMC",   {"NUV": 14, "MAT": 15}, "KSNDMC weather station"),
    "KSNDMC_ADDON":  (2, "KSNDMC_ADDON", ("MAT",),       "TWSRFE-DMC", {}, "KSNDMC add-on (weather and rain)"),
    "SPATIKA_GEN":   (2, "SPATIKA_GEN",  ("MAT",),       "TWSRFE-GEN", {}, "Spatika weather and rain"),
    "SPATIKA_TWSRP": (3, "SPATIKA_GEN",  ("MAT",),       "TWSRPE-GEN", {}, "Spatika weather, rain and pressure"),
}
FIELD = ["KSNDMC_TRG", "BIHAR_TRG", "KSNDMC_TWS"]
GROUPS = {"standard": FIELD, "all": list(TYPES), "trg": ["KSNDMC_TRG", "BIHAR_TRG"], "tws": ["KSNDMC_TWS"], "bihar": ["BIHAR_TRG"],
          "ksndmc": ["KSNDMC_TRG", "KSNDMC_TWS"], "spatika": ["SPATIKA_GEN", "SPATIKA_TWSRP"], "addon": ["KSNDMC_ADDON"]}
FLASH = {"8": ("FlashSize=8M", "partitions.csv"), "4": ("FlashSize=4M", "partitions_4mb.csv"), "16": ("FlashSize=16M,FlashFreq=80", "partitions_16mb.csv")}
SOURCE = [":(glob)" + x for x in ("*.ino", "*.h", "*.c", "partitions*.csv", "build_all_configs.py")]
HEAD = ["| Config | LCD version (`fw_version.txt`) | OTA type | Size (bytes) | CRC32 | Image ID | Built from |", "|---|---|---|---|---|---|---|"]

HELP = """ESP32 (AIO9) releases                                  version now: v{ver}

  release.py list                         configurations, and what this version's folder holds
  release.py notes                        start the release notes and show what changed since the last release
  release.py build [WHAT] [options]       compile, test and put the files into the release folder
  release.py check                        check the release folder: checksums, names, the three copies equal, notes
  release.py email [WHAT] [options]       PDF of the notes + zip files + the text of the e-mail (it sends nothing)

WHAT (several, with spaces; nothing = standard)
  standard   KSNDMC_TRG, BIHAR_TRG, KSNDMC_TWS, each for both displays (6 files)
  all        standard, KSNDMC_ADDON, SPATIKA_GEN, SPATIKA_TWSRP (9 files)
  groups     trg  tws  bihar  ksndmc  spatika  addon
  one type   BIHAR_TRG            both displays
  one file   BIHAR_TRG_MAT        Matrix;   BIHAR_TRG_NUV   Nuvoton

Options of build and email
  --display mat|nuv|both                  only one display                          (both)
  --flash 8|4|16                          flash size of the board                   (8)
Options of build
  --replace                               this version is in the folder already: put the new files in its place
                                          (the old ones are kept in bench/work/replaced)
  --dirty                                 build although the source is not committed (tests only; written into the notes)
Option of email
  --with sd|ota|factory                   what to send, with commas: --with sd,ota  (sd)
Option of all
  --out FOLDER                            another release folder (to try something)  ({base})

Examples
  release.py build                        the normal release
  release.py build BIHAR_TRG              Bihar only, both displays; other files in the folder stay
  release.py build KSNDMC_TWS_MAT --flash 4
  release.py email --with sd,ota
  release.py email bihar --display mat    one zip with the Bihar Matrix files and notes for them only
"""


def base(opt): return os.path.abspath(opt.get("--out") or os.environ.get("AIO9_RELEASE_DIR") or os.path.join(P, "../RELEASE/AIO9"))
def version(): return define(CFG_H, "FIRMWARE_VERSION").lstrip("v")
def notes_path(out): return os.path.join(out, "RELEASE_NOTES_%s.md" % os.path.basename(out))
def parts(n):
    m = re.fullmatch(r"(.+)_(NUV|MAT)(?:_(4|16)mb)?", n)
    return (m[1], m[2], m[3] or "8") if m and m[1] in TYPES else None
def lcd(n): t, d, _ = parts(n); return f"{TYPES[t][3]}-{version()}-{d[0]}"


def select(what, opt):
    disp = {"mat": ["MAT"], "matrix": ["MAT"], "nuv": ["NUV"], "nuvoton": ["NUV"], "both": ["NUV", "MAT"]}.get(opt.get("--display", "both").lower())
    fl = opt.get("--flash", "8").lower().replace("mb", "")
    if not disp: die("--display is mat, nuv or both")
    if fl not in FLASH: die("--flash is 8, 4 or 16")
    res = []
    for w in what or ["standard"]:
        m = re.fullmatch(r"(.+?)_(NUV|MAT)(?:_(4|16)MB)?", w.upper())
        if w.lower() in GROUPS: cand = [(t, d, fl) for t in GROUPS[w.lower()] for d in TYPES[t][2] if d in disp]
        elif w.upper() in TYPES: cand = [(w.upper(), d, fl) for d in TYPES[w.upper()][2] if d in disp]
        elif m and m[1] in TYPES:
            if m[2] not in TYPES[m[1]][2]: die(f"{m[1]} has no {m[2]} display version")
            cand = [(m[1], m[2], m[3] or fl)]
        else: die(f"unknown configuration {w}: see help")
        for t, d, f in cand:
            n = f"{t}_{d}" + ("" if f == "8" else f"_{f}mb")
            if n not in res: res.append(n)
    if not res: die("nothing chosen: that type has only the Matrix display")
    return res


def files_of(v, n): return {"ota": f"OTA/AIO9_{v}_{n}.bin", "sd": f"SD_CARD/SD_{v}_{n}/firmware.bin", "fac": f"FACTORY_USB/{n}/firmware.bin"}
def in_folder(out):
    d = os.path.join(out, "OTA"); v = os.path.basename(out)
    names = [f[len(f"AIO9_{v}_"):-4] for f in (os.listdir(d) if os.path.isdir(d) else []) if f.startswith(f"AIO9_{v}_") and f.endswith(".bin")]
    order = [f"{t}_{x}{s}" for s in ("", "_4mb", "_16mb") for t in TYPES for x in ("NUV", "MAT")]
    return sorted((n for n in names if parts(n)), key=order.index)


def office_key():
    s = os.path.join(P, "secrets.h")
    if not os.path.exists(s): die("no secrets.h: a release needs the keys")
    k = define(s, "SEC_OFFICE_CMD")
    if not k or len(k) < 32: die("SEC_OFFICE_CMD in secrets.h is missing or too short")
    return k.encode()


def image_faults(b, n, key):
    bad = []
    if b[:1] != b"\xe9" or b[0x20:0x24] != bytes.fromhex("3254cdab"): bad.append("not an ESP32 firmware image")
    i = b.find(b"AIOOTA1\0"); t, d, _ = parts(n)                 # the block the unit and the office page read
    if i < 0 or b.count(b"AIOOTA1\0") != 1: bad.append("no AIOOTA1 block (type and version) in the image")
    else:
        typ = int.from_bytes(b[i+8:i+12], "little"); ver = b[i+12:i+28].split(b"\0")[0].decode("ascii", "replace")
        if ver != version(): bad.append(f"the image says version {ver}")
        if TYPES[t][4].get(d, 0) != typ: bad.append(f"the image is of type {typ}")
        if (TYPES[t][3] + "-").encode() not in b: bad.append(f"{TYPES[t][3]} is not in the image")
    if key not in b: bad.append("the office key is not in the image")
    return bad


def image_id(b): return b[0xB0:0xB4].hex().upper()


def compile_one(n, jobs):
    t, d, f = parts(n); fq, csv = FLASH[f]; src = f"{WORK}/src/{n}/AIO9_5.0"; binp = f"{WORK}/bin/{n}"; log = f"{WORK}/log/{n}.txt"
    maxs = next(int(c[4].strip(), 0) for c in (l.split(",") for l in read(f"{P}/{csv}").splitlines()) if c[0].strip() == "app0")
    shutil.rmtree(binp, ignore_errors=True)
    r, o = run([f"{ACLI}/arduino-cli", "--config-file", f"{ACLI}/cfg.yaml", "compile", "--jobs", str(jobs), "--fqbn", f"esp32:esp32:esp32:{fq},FlashMode=dio",
                "--build-property", f"upload.maximum_size={maxs}", "--output-dir", binp, src], log=log)
    if r: return n, [f"compile error, see {log}"], 0
    size = os.path.getsize(f"{binp}/AIO9_5.0.ino.bin"); bad = []
    w = o.count("warning:")
    if w: bad.append(f"{w} compiler warnings, see {log}")
    if size * 100 > maxs * 96: bad.append(f"{size} bytes: less than 4 % of the {maxs} byte slot left")
    return n, bad, size


def recipe():
    spec = importlib.util.spec_from_file_location("bac", f"{P}/build_all_configs.py"); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
    return m


def prepare(m, n):
    """A copy of the source with the release settings of build_all_configs.py (one place for them)."""
    t, d, f = parts(n); system, unit = TYPES[t][:2]; src = f"{WORK}/src/{n}/AIO9_5.0"; shutil.rmtree(src, ignore_errors=True); os.makedirs(src)
    for x in sorted(os.listdir(P)):
        if x.endswith((".ino", ".h", ".c")): shutil.copy(f"{P}/{x}", src)
    shutil.copy(f"{P}/{FLASH[f][1]}", f"{src}/partitions.csv")
    m.USER_CONFIG_H = m.Path(f"{src}/user_config.h"); m.BACKUP_CONFIG = m.Path(CFG_H)
    with contextlib.redirect_stdout(io.StringIO()): m.update_config(system, unit, disable_webserver=(f == "4"), use_nuvoton_ui=int(d == "NUV"))
    want = {"SYSTEM": str(system), "UNIT_CFG": unit, "USE_NUVOTON_UI": str(int(d == "NUV")), "DEBUG": "0", "ENABLE_CALIB_TEST": "0"}
    for k, v in want.items():
        if define(f"{src}/user_config.h", k) != v: die(f"{n}: {k} is not {v} in the copy that would be built")


def builds_table(out):
    info = info_load(out); v = os.path.basename(out); rows = list(HEAD)
    for n in in_folder(out):
        b = read(os.path.join(out, files_of(v, n)["ota"]), "rb"); t, d, _ = parts(n); i = info.get(n, {})
        rows.append(f"| {n} | `{lcd(n)}` | {TYPES[t][4].get(d, '-')} | {len(b):,} | {crc(b)} | {image_id(b)} | {i.get('commit', '-') if i.get('crc') == crc(b) else '-'} |")
    return rows


def last_release(opt):
    """Commit of the newest release: BUILD_INFO.json, else the commit named in its notes."""
    b = base(opt); vs = sorted((x for x in (os.listdir(b) if os.path.isdir(b) else []) if re.fullmatch(r"v\d+\.\d+", x)), key=lambda x: [int(y) for y in x[1:].split(".")], reverse=True)
    for v in vs:
        out = os.path.join(b, v); c = sorted((i["built"], i["commit"]) for i in info_load(out).values())
        if not c and os.path.exists(notes_path(out)):
            c = [("", x) for x in re.findall(r"git `([0-9a-f]{7,})`", read(notes_path(out)))[:1]]
        if c: return v, c[-1][1].split()[0]
    return None, None


def cmd_list(what, opt):
    out = os.path.join(base(opt), "v" + version()); have = in_folder(out); info = info_load(out); v, c = last_release(opt)
    print(f"Configurations (source is v{version()}, {git(P, 'rev-parse', '--short', 'HEAD')}):")
    for t, (s, u, d, l, o, f) in TYPES.items(): print(f"  {t:14} {'/'.join(d):8} {f:38} {l}-{version()}-{'|'.join(x[0] for x in d)}")
    print(f"\nIn {out}: {'nothing yet' if not have else ''}")
    for n in have:
        i = info.get(n, {}); print(f"  {n:24} {i.get('built', 'built before this skill')} {i.get('commit', '')}")
    if c:
        ch = changes(P, SOURCE, c); print(f"\nFirmware changes since {v} ({c}): {len(ch.splitlines()) if ch else 'none'}" + ("\n  " + ch.replace("\n", "\n  ") if ch else ""))


def cmd_notes(what, opt):
    v, out = "v" + version(), os.path.join(base(opt), "v" + version()); p = notes_path(out); lv, c = last_release(opt)
    if os.path.exists(p): print(f"The notes are there already: {p}")
    else:
        write(p, read(f"{ASSETS}/notes_template.md").replace("{VER}", v[1:]).replace("{DATE}", now("%d %b %Y"))); print(f"Started: {p}")
    if in_folder(out):
        md = table_replace(read(p), "Config", builds_table(out), "Builds"); write(p, md)
    print(f"\nFirmware changes since {lv} ({c}):\n" + (changes(P, SOURCE, c) or "none"))
    t = todo(read(p)); print(f"\nStill to write ({len(t)}):\n" + "\n".join(t) if t else "\nNothing left marked TODO.")


def cmd_build(what, opt):
    names = select(what, opt); v = "v" + version(); out = os.path.join(base(opt), v); key = office_key()
    dirty = git(P, "status", "--porcelain", "--", *SOURCE); commit = git(P, "rev-parse", "--short", "HEAD") + (" + uncommitted" if dirty else "")
    if dirty and "--dirty" not in opt: die("the firmware source has changes that are not committed:\n" + dirty)
    old = [n for n in names if n in in_folder(out)]
    if old and "--replace" not in opt: die(f"{v} already has {', '.join(old)}.\nRaise FIRMWARE_VERSION in user_config.h, or use --replace if this version never went to the field.")
    print(f"Release {v} from {commit}: {', '.join(names)}"); os.makedirs(f"{WORK}/log", exist_ok=True)
    try: os.mkdir(f"{WORK}/running")
    except FileExistsError: die(f"another release build is going (or was cut off: remove {WORK}/running)")
    try:
        m = recipe(); [prepare(m, n) for n in names]; faults = []
        with concurrent.futures.ThreadPoolExecutor(4) as ex:
            tests = ex.submit(run, ["bash", f"{P}/bench/tests/run_all.sh"], None, f"{WORK}/log/host_tests.txt")
            for n, bad, size in ex.map(lambda n: compile_one(n, 3), names):
                img = f"{WORK}/bin/{n}/AIO9_5.0.ino.bin"
                if size:
                    bad += image_faults(read(img, "rb"), n, key)
                    with contextlib.redirect_stdout(io.StringIO()) as o: ok = m.check_rtc_layout(img[:-4] + ".elf")
                    if not ok: bad.append("RTC memory: " + o.getvalue().strip())
                print(f"  {'FAIL' if bad else 'OK  '} {n:24} {size:,} bytes {'; '.join(bad)}", flush=True); faults += bad
                if size > m.FLEET_MIN_APP_SLOT: print(f"       NOTE: too big for units on the Feb 2026 partition table")
            r, o = tests.result()
        print(f"  {'FAIL' if r else 'OK  '} host tests: {o.strip().splitlines()[-1]}")
        if r or faults: die("nothing was put into the release folder. Logs: " + WORK + "/log")
        # all good: the old files aside, the new ones in
        new = {}
        for n in names:
            b = read(f"{WORK}/bin/{n}/AIO9_5.0.ino.bin", "rb"); f = files_of(v, n)
            for x in f.values(): new[x] = b
            new[f"SD_CARD/SD_{v}_{n}/fw_version.txt"] = lcd(n)
            for s in ("bootloader", "partitions"): new[f"FACTORY_USB/{n}/{s}.bin"] = read(f"{WORK}/bin/{n}/AIO9_5.0.ino.{s}.bin", "rb")
            new[f"FACTORY_USB/{n}/boot_app0.bin"] = read(f"{P}/flash_files/boot_app0.bin", "rb")
        kept = keep_old(list(new) + ["SD_CARD/README.txt", "SHA256SUMS.txt", "BUILD_INFO.json", os.path.basename(notes_path(out))], out, KEEP)
        for x, b in new.items(): write(os.path.join(out, x), b)
        info = info_load(out)
        for n in names: info[n] = {"commit": commit, "built": now(), "crc": crc(new[files_of(v, n)["ota"]])}
        info_save(out, info)
        write(f"{out}/SD_CARD/README.txt", sd_readme(v, in_folder(out)))
    finally: os.rmdir(f"{WORK}/running")
    if kept: print(f"  The files replaced are kept in {kept}")
    others = [n for n in in_folder(out) if n not in names and info.get(n, {}).get("commit") != commit]
    if others: print(f"  NOTE: not built now, from other source: {', '.join(others)}")
    sums_write(out); cmd_notes([], opt); print(f"\nIn the release folder: {out}")


def sd_readme(v, names):
    rows = "\n".join(f"{'SD_%s_%s' % (v, n):32} {lcd(n):20} {TYPES[parts(n)[0]][5]}, {'Nuvoton' if parts(n)[1] == 'NUV' else 'Matrix'}"
                     + ("" if parts(n)[2] == "8" else f", {parts(n)[2]} MB board") for n in names)
    return read(f"{ASSETS}/SD_README.txt").replace("{VER}", v[1:]).replace("{LIST}", rows)


def faults_of(out, names, key):
    v = os.path.basename(out); bad = []
    for n in names:
        got = {k: os.path.join(out, f) for k, f in files_of(v, n).items()}; miss = [k for k, f in got.items() if not os.path.exists(f)]
        if miss: bad.append(f"{n}: no {', '.join(miss)} file"); continue
        b = read(got["ota"], "rb"); bad += [f"{n}: {x}" for x in image_faults(b, n, key)]
        if len({sha(f) for f in got.values()}) != 1: bad.append(f"{n}: the OTA, SD card and factory files are not the same")
        if read(os.path.join(out, f"SD_CARD/SD_{v}_{n}/fw_version.txt")).strip() != lcd(n): bad.append(f"{n}: wrong fw_version.txt")
        p = notes_path(out)
        if not os.path.exists(p) or not re.search(r"\| %s \|.*%s.*%s" % (n, crc(b), image_id(b)), read(p)): bad.append(f"{n}: CRC32 or image ID in the notes is not this file's (run: notes)")
    return bad


def cmd_check(what, opt):
    out = os.path.join(base(opt), "v" + version()); names = in_folder(out)
    if not names: die("nothing in " + out)
    bad = faults_of(out, names, office_key()) + sums_check(out); p = notes_path(out)
    if os.path.exists(p): bad += ["notes: " + x for x in todo(read(p))]
    print("\n".join("FAIL " + x for x in bad) if bad else f"OK {out}: {len(names)} configurations, checksums, names, office key, notes"); sys.exit(1 if bad else 0)


def cmd_email(what, opt):
    v = "v" + version(); out = os.path.join(base(opt), v); have = in_folder(out); names = [n for n in (select(what, opt) if what or opt.get("--display") or opt.get("--flash") else have)]
    miss = [n for n in names if n not in have]
    if miss or not names: die(f"not in {out}: {', '.join(miss) or 'anything'}. Build first.")
    kinds = [x.strip() for x in opt.get("--with", "sd").lower().split(",")]
    if not kinds or set(kinds) - {"sd", "ota", "factory"}: die("--with is sd, ota, factory, or several with commas")
    bad = faults_of(out, names, office_key()) + sums_check(out)
    if bad: die("the release folder is not right:\n" + "\n".join(bad))
    md = read(notes_path(out))
    if todo(md): die("the release notes are not finished:\n" + "\n".join(todo(md)))
    part = set(names) != set(have); tag = ("_" + ("+".join(names) if len(names) <= 2 else f"{len(names)}_TYPES")) if part else ""
    if part: md = filter_rows(md, "Config", names)
    pdfp = os.path.join(out, f"RELEASE_NOTES_{v}{tag}.pdf"); pdf(md, pdfp); made = []
    for k in kinds:
        top = f"AIO9_{v}{tag}_" + {"sd": "SD_CARD", "ota": "OTA", "factory": "FACTORY_USB"}[k]; e = []
        for n in names:
            if k == "sd": e += [(f"SD_{v}_{n}/{x}", f"{out}/SD_CARD/SD_{v}_{n}/{x}") for x in ("firmware.bin", "fw_version.txt")]
            elif k == "ota": e.append((f"AIO9_{v}_{n}.bin", f"{out}/OTA/AIO9_{v}_{n}.bin"))
            else: e += [(f"{n}/{x}", f"{out}/FACTORY_USB/{n}/{x}") for x in ("bootloader.bin", "partitions.bin", "boot_app0.bin", "firmware.bin")]
        e.append(("SHA256SUMS.txt", "".join(f"{sha(p)}  {a}\n" for a, p in e).encode()))
        if k == "sd": e.append(("README.txt", sd_readme(v, names).encode()))
        e.append(("RELEASE_NOTES.pdf", pdfp)); z = os.path.join(base(opt), top + ".zip"); zip_make(z, [(f"{top}/{a}", b) for a, b in e]); made.append(z)
    subject = f"AIO9 (ESP32) firmware release {v}" + (f": {', '.join(names)}" if part and len(names) <= 2 else "") + (" for testing" if re.search("for testing|release candidate|test stations only", md, re.I) else "")
    t = os.path.join(out, f"EMAIL_{v}{tag}.txt"); write(t, email_text(md, subject, names, made))
    for z in made: print(f"{z}  ({os.path.getsize(z)/1e6:.1f} MB)")
    print(f"{pdfp}\n{t}")
    if sum(map(os.path.getsize, made)) > MAIL_LIMIT: print("NOTE: together too big for one e-mail (Gmail: 25 MB after encoding). Send them one by one.")


if __name__ == "__main__":
    a = sys.argv[1:]; c = a[0] if a else "help"
    if c in ("help", "-h", "--help") or "--help" in a or "-h" in a: print(HELP.format(ver=version(), base="../RELEASE/AIO9")); sys.exit()
    f = {"list": cmd_list, "notes": cmd_notes, "build": cmd_build, "check": cmd_check, "email": cmd_email}.get(c) or die(f"unknown command {c}: see help")
    f(*options(a[1:], {"--display": True, "--flash": True, "--with": True, "--out": True, "--replace": False, "--dirty": False}))
