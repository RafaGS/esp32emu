#!/usr/bin/env python3
"""esp32emu's build matrix: the sibling projects at the revisions
tools/matrix.json pins, built from fresh checkouts for their boards, and the
ROM-free host tests (CLAUDE.md, "Build matrix").

    build_matrix.py pin [--force]
        Each project's HEAD (../<name>) into matrix.json. Refuses a project
        with uncommitted changes or a HEAD its origin hasn't got, unless
        --force (then the revision may exist only on this computer).

    build_matrix.py run [--set smoke|variants|all|NAME:BOARD[:VARIANT],...]
                        [--emu tree|REV] [--work DIR] [--no-host] [--no-builds]
                        [--keep]
        In WORK (default build/matrix/<date-time> in esp32emu): esp32emu as
        --emu says (tree, the default: this working tree, uncommitted
        changes and all, through a symlink; or a clone at REV), and each
        project the set names cloned at its pinned revision beside it (from
        ../<name> when that has the revision, else from the origin next to
        esp32emu's). Then the host tests (esp32emu's own, and those
        matrix.json gives the projects in the set), then each build: a
        fresh build folder and sdkconfig from the project's defaults (a
        variant's lines first), ccache when installed. A build folder is
        deleted once built unless --keep; the logs stay. WORK/report.md
        and results.json say what passed, the builds' sizes and times.
        Exit status 1 if anything failed.

Sets: smoke (matrix.json's: one machine per board, ~10 minutes), variants
(the configurations a measurement uses: heap tracing), all (every project on
each of its boards, then the variants: hours from cold, far less with a warm
ccache). Run it in ESP-IDF's environment, the version matrix.json names:
    bash -c '. ~/.espressif/tools/activate_idf_v5.5.6.sh >/dev/null 2>&1; \\
             python3 tools/build_matrix.py run --set smoke'
"""
import argparse
import datetime
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

EMU = Path(__file__).resolve().parents[1]
SIBLINGS = EMU.parent
MANIFEST = EMU / "tools" / "matrix.json"

# esp32emu's ROM-free host tests: (name, shell command run in esp32emu)
HOST_TESTS = [
    ("diskspace", "make -C components/diskspace/test run"),
    ("emudbg", "make -C components/emudbg/test run"),
    ("term", "make -C components/term/test test"),
    ("scsi", "make -C components/scsi/test test"),
    ("z8530", "make -C components/z8530/test test"),
    ("musashi", "make -C components/musashi/test run run-prefetch run-020 run-030 run-st run-packed run-hostloop"),
    ("arm2", "make -C components/arm2/test test"),
    ("m6809", "make -C components/m6809/test test"),
    ("m6502 opcodes", "make -C components/m6502/test build/opcodes && components/m6502/test/build/opcodes"),
    ("w65816 irq diff", "make -C components/w65816/test build/irq build/diff && "
                        "components/w65816/test/build/irq && components/w65816/test/build/diff"),
    ("presenter snapshots", "python3 -I tools/test_presenter_snapshots.py"),
    ("tab5 flush", "python3 -I tools/test_tab5_flush.py"),
]

TARGETS = {"matouch": "esp32s3", "tab5": "esp32p4"}


def git(repo, *args, check=True):
    r = subprocess.run(["git", "-C", str(repo)] + list(args), capture_output=True, text=True)
    if check and r.returncode != 0:
        raise SystemExit(f"git {' '.join(args)} in {repo}: {r.stderr.strip()}")
    return r.stdout.strip()


def load():
    return json.loads(MANIFEST.read_text())


def save(m):
    """As JSON, a project a line"""
    parts = []
    for k, v in m.items():
        if k == "projects":
            rows = ",\n".join(f"    {json.dumps(n)}: {json.dumps(p)}" for n, p in v.items())
            parts.append(f'  "projects": {{\n{rows}\n  }}')
        else:
            parts.append(f"  {json.dumps(k)}: " + json.dumps(v, indent=2).replace("\n", "\n  "))
    MANIFEST.write_text("{\n" + ",\n".join(parts) + "\n}\n")


def pin(args):
    m = load()
    bad = []
    for name, p in m["projects"].items():
        repo = SIBLINGS / name
        if not (repo / ".git").exists():
            bad.append(f"{name}: no {repo}")
            continue
        head = git(repo, "rev-parse", "HEAD")
        dirty = [l for l in git(repo, "status", "--porcelain").splitlines() if not l.startswith("??")]
        pushed = git(repo, "branch", "-r", "--contains", head, check=False)
        if (dirty or not pushed) and not args.force:
            bad.append(f"{name}: " + ("uncommitted changes" if dirty else f"{head[:7]} not on its origin"))
            continue
        if p.get("rev") != head:
            print(f"{name}: {str(p.get('rev'))[:7]} -> {head[:7]} {git(repo, 'log', '-1', '--format=%s', head)}")
        p["rev"] = head
    if bad:
        print("not pinned:\n  " + "\n  ".join(bad))
    m["pinned"] = datetime.date.today().isoformat()
    save(m)
    return 1 if bad else 0


def idf_version():
    path = os.environ.get("IDF_PATH")
    if not path or shutil.which("idf.py") is None:
        raise SystemExit("not in ESP-IDF's environment (IDF_PATH, idf.py): see --help")
    v = Path(path, "tools", "cmake", "version.cmake").read_text()
    return ".".join(re.search(rf"IDF_VERSION_{k} (\d+)", v).group(1) for k in ("MAJOR", "MINOR", "PATCH"))


def items_of(m, spec):
    if spec in ("smoke", "variants"):
        names = m["sets"][spec]
    elif spec == "all":
        names = [f"{n}:{b}" for n, p in m["projects"].items() for b in p["boards"]] + m["sets"]["variants"]
    else:
        names = spec.split(",")
    items = []
    for s in names:
        parts = s.split(":")
        name, board, variant = parts[0], parts[1], parts[2] if len(parts) > 2 else None
        if name not in m["projects"] or board not in m["projects"][name]["boards"]:
            raise SystemExit(f"{s}: not in matrix.json's projects and their boards")
        if variant and board not in m["variants"].get(variant, {}):
            raise SystemExit(f"{s}: matrix.json has no variant {variant} for {board}")
        items.append((name, board, variant))
    return items


def checkout(work, name, rev):
    dest = work / name
    if dest.exists():
        return dest
    local = SIBLINGS / name
    if (local / ".git").exists() and subprocess.run(["git", "-C", str(local), "cat-file", "-e", rev + "^{commit}"],
                                                    capture_output=True).returncode == 0:
        source = str(local)
    else:
        origin = git(EMU, "remote", "get-url", "origin")
        source = re.sub(r"esp32emu(\.git)?$", name + r"\1", origin)
    r = subprocess.run(["git", "clone", "--quiet", "--no-checkout", source, str(dest)], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"clone of {name} from {source}: {r.stderr.strip()}")
    git(dest, "checkout", "--quiet", "--detach", rev)
    return dest


def shell(cmd, cwd, log, env=None):
    t0 = time.time()
    with open(log, "w") as f:
        f.write(f"$ {cmd}\n(in {cwd})\n")
        f.flush()
        r = subprocess.run(cmd, shell=True, cwd=cwd, stdout=f, stderr=subprocess.STDOUT, env=env)
    return r.returncode == 0, time.time() - t0


def run(args):
    m = load()
    version = idf_version()
    if version != m["idf"]:
        raise SystemExit(f"ESP-IDF {version} here, matrix.json wants {m['idf']}")
    items = items_of(m, args.set) if not args.no_builds or not args.no_host else []
    work = Path(args.work or EMU / "build" / "matrix" / datetime.datetime.now().strftime("%Y%m%d-%H%M%S")).resolve()
    logs = work / "logs"
    logs.mkdir(parents=True, exist_ok=True)

    emu = work / "esp32emu"
    if args.emu == "tree":
        if not emu.exists():
            emu.symlink_to(EMU)
        emu_rev = git(EMU, "rev-parse", "HEAD")
        dirty = [l for l in git(EMU, "status", "--porcelain").splitlines() if not l.startswith("??")]
        emu_desc = f"working tree at {emu_rev[:7]}" + (f", {len(dirty)} files changed" if dirty else "")
    else:
        emu = checkout(work, "esp32emu", git(EMU, "rev-parse", args.emu))
        emu_rev = git(emu, "rev-parse", "HEAD")
        emu_desc = f"{emu_rev[:7]} (a clone)"
    print(f"work: {work}\nesp32emu: {emu_desc}; ESP-IDF {version}; matrix.json pinned {m.get('pinned', '?')}",
          flush=True)

    results = []

    def record(kind, name, ok, secs, log, **extra):
        results.append(dict(kind=kind, name=name, ok=ok, secs=round(secs), log=str(log.relative_to(work)), **extra))
        print(f"{'ok    ' if ok else 'FAILED'} {kind:5} {name:34} {secs:6.0f} s"
              + (f"  {extra['app_kb']} KB, {extra['free_pct']}% free" if extra.get("app_kb") else ""), flush=True)

    projects = sorted({n for n, _, _ in items})
    if not args.no_host:
        for name, cmd in HOST_TESTS:
            log = logs / ("host-" + re.sub(r"\W+", "-", name) + ".log")
            ok, secs = shell(cmd, emu, log)
            record("host", "esp32emu " + name, ok, secs, log)
        for name in projects:
            cmd = m["projects"][name].get("host")
            if cmd:
                src = checkout(work, name, m["projects"][name]["rev"])
                log = logs / f"host-{name}.log"
                ok, secs = shell(cmd, src, log)
                record("host", f"{name} ({cmd.split()[-1]})", ok, secs, log)

    env = dict(os.environ)
    env.pop("IDF_TARGET", None)
    ccache = shutil.which("ccache") is not None
    if ccache:
        env["CCACHE_BASEDIR"] = str(work)        # paths relative to it: hits across runs
    if not args.no_builds:
        for name, board, variant in items:
            src = checkout(work, name, m["projects"][name]["rev"])
            label = f"{name}:{board}" + (f":{variant}" if variant else "")
            bdir = src / ("build-" + board + (f"-{variant}" if variant else ""))
            bdir.mkdir(exist_ok=True)
            if variant:
                (bdir / "sdkconfig").write_text("\n".join(m["variants"][variant][board]) + "\n")
            cmd = (f"idf.py -B {bdir} -DIDF_TARGET={TARGETS[board]} -DSDKCONFIG={bdir}/sdkconfig"
                   + (" --ccache" if ccache else "") + " build")
            log = logs / f"build-{label.replace(':', '-')}.log"
            ok, secs = shell(cmd, src, log, env)
            size = re.search(r"binary size (0x[0-9a-f]+) bytes\. Smallest app partition is 0x[0-9a-f]+ bytes\. "
                             r"0x[0-9a-f]+ bytes \((\d+)%\) free", log.read_text(errors="replace"))
            extra = dict(app_kb=int(size.group(1), 16) // 1024, free_pct=int(size.group(2))) if size else {}
            if variant and ok:
                # the variant's lines must have survived the defaults
                have = set((bdir / "sdkconfig").read_text().splitlines())
                lost = [l for l in m["variants"][variant][board] if l.startswith("CONFIG_") and l not in have]
                if lost:
                    ok = False
                    with open(log, "a") as f:
                        f.write("variant lines not in the final sdkconfig: " + ", ".join(lost) + "\n")
            record("build", label, ok, secs, log, **extra)
            if ok and not args.keep:
                shutil.rmtree(bdir, ignore_errors=True)

    revs = {n: m["projects"][n]["rev"][:7] for n in projects}
    failed = [r for r in results if not r["ok"]]
    (work / "results.json").write_text(json.dumps(dict(esp32emu=emu_desc, idf=version, revisions=revs,
                                                       results=results), indent=2) + "\n")
    lines = [f"# Build matrix {work.name}", "",
             f"esp32emu {emu_desc}, ESP-IDF {version}, matrix.json pinned {m.get('pinned', '?')}"
             + (f"; projects at {', '.join(f'{n} {r}' for n, r in revs.items())}" if revs else ""), "",
             "| | what | result | seconds | app | free | log |", "|---|---|---|---|---|---|---|"]
    for r in results:
        lines.append(f"| {r['kind']} | {r['name']} | {'ok' if r['ok'] else '**FAILED**'} | {r['secs']} | "
                     f"{str(r.get('app_kb', '')) + ' KB' if r.get('app_kb') else ''} | "
                     f"{str(r['free_pct']) + '%' if r.get('free_pct') is not None else ''} | {r['log']} |")
    lines += ["", f"{len(results) - len(failed)} of {len(results)} passed."]
    (work / "report.md").write_text("\n".join(lines) + "\n")
    print(f"\n{len(results) - len(failed)} of {len(results)} passed; {work / 'report.md'}")
    return 1 if failed else 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    pp = sub.add_parser("pin")
    pp.add_argument("--force", action="store_true")
    pr = sub.add_parser("run")
    pr.add_argument("--set", default="smoke")
    pr.add_argument("--emu", default="tree")
    pr.add_argument("--work")
    pr.add_argument("--no-host", action="store_true")
    pr.add_argument("--no-builds", action="store_true")
    pr.add_argument("--keep", action="store_true")
    a = p.parse_args()
    return pin(a) if a.cmd == "pin" else run(a)


if __name__ == "__main__":
    sys.exit(main())
