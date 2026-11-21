#!/usr/bin/env python3
"""Reproducible private -O2 Guest library and BusyBox build (no disk writes)."""

from pathlib import Path
import shutil, subprocess, os, concurrent.futures
import argparse, shlex

parser = argparse.ArgumentParser(
    description="Build -O2 guest libc and a private BusyBox copy without changing source artifacts."
)
parser.add_argument("--clang", required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
r = Path(__file__).resolve().parents[1]
out = args.output.resolve()
if out == r or out == r / "build-user" or out == r / "busybox-1.37.0":
    parser.error("a private output directory is required")
out.mkdir(parents=True, exist_ok=True)
cc = str(Path(args.clang).resolve())
bb = out / "busybox"
if not bb.exists():
    shutil.copytree(
        r / "busybox-1.37.0",
        bb,
        ignore=shutil.ignore_patterns(
            "*.o", "*.a", "busybox", "busybox_unstripped*", ".config*", ".git", "*.cmd"
        ),
    )
stamp = out / "compiler.stamp"
compiler_stat = Path(cc).stat()
signature = f"{cc} {compiler_stat.st_mtime_ns} {compiler_stat.st_size} -O2"
if not stamp.exists() or stamp.read_text() != signature:
    subprocess.run(["make", "clean"], cwd=bb, check=True)
obj = out / "lib"
obj.mkdir(exist_ok=True)
sources = [r / "user/crt/start.c"] + [
    r / "user/lib" / f"{n}.c"
    for n in [
        "libsys",
        "libthread",
        "libc_string",
        "libc_stdio",
        "libc_stdlib",
        "libc_syscalls",
        "libc_time",
        "libc_signal",
        "libc_regex",
        "libc_misc",
        "compiler_rt_divmod",
        "compiler_rt_softfloat",
    ]
]


def compile(s):
    subprocess.run(
        [
            cc,
            "--target=lamp-unknown-unknown",
            "-ffreestanding",
            "-fno-builtin",
            "-fno-stack-protector",
            "-fomit-frame-pointer",
            "-fno-optimize-sibling-calls",
            "-O2",
            "-I" + str(r / "user/include"),
            "-I" + str(r / "user/sysroot/include"),
            "-c",
            str(s),
            "-o",
            str(obj / (s.stem + ".o")),
        ],
        check=True,
    )


with concurrent.futures.ThreadPoolExecutor(8) as pool:
    list(pool.map(compile, sources))
s = (r / "user/lamp-cc.sh").read_text()
s = s.replace(
    'REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"', "REPO_ROOT=" + shlex.quote(str(r))
).replace("${REPO_ROOT}/build-user/", str(obj) + "/")
wrapper = out / "lamp-cc.sh"
wrapper.write_text(s)
wrapper.chmod(0o755)
s = (
    (bb / "networking/nslookup.c")
    .read_text()
    .replace("#define USE_LIBC_RESOLV 1", "#define USE_LIBC_RESOLV 0")
)
(bb / "networking/nslookup.c").write_text(s)
for f in ["procps/free.c", "procps/uptime.c"]:
    p = bb / f
    p.write_text(
        p.read_text().replace(
            "#ifdef __linux__\n# include <sys/sysinfo.h>\n#endif",
            "#include <sys/sysinfo.h>",
        )
    )
env = os.environ.copy()
env["LAMP_CLANG"] = cc
env["LAMP_LD"] = str(Path(cc).with_name("ld.lld"))
env["KCONFIG_ALLCONFIG"] = str(r / "user/busybox_lamp_min.config")
subprocess.run(["make", "allnoconfig"], cwd=bb, env=env, check=True)
p = bb / ".config"
lines = p.read_text().splitlines()
config = (r / "user/busybox_lamp_min.config").read_text().splitlines()
for line in config:
    if line.startswith("CONFIG_"):
        name = line.split("=")[0]
    elif line.startswith("# CONFIG_") and line.endswith(" is not set"):
        name = line.split()[1]
    else:
        continue
    lines = [
        v
        for v in lines
        if not v.startswith(name + "=") and v != "# " + name + " is not set"
    ]
    lines.append(line)
includes = (
    " ".join(
        shlex.quote("-I" + str(r / p)) for p in ["user/sysroot/include", "user/include"]
    )
    + " -O2"
)
lines = [
    (
        v
        if not v.startswith("CONFIG_EXTRA_CFLAGS=")
        else 'CONFIG_EXTRA_CFLAGS="' + includes.replace('"', '\\"') + '"'
    )
    for v in lines
]
p.write_text("\n".join(lines) + "\n")
subprocess.run(["make", "silentoldconfig"], cwd=bb, env=env, check=True)
subprocess.run(
    [
        "make",
        "-j8",
        "CC=" + str(wrapper),
        "LD=" + str(Path(cc).with_name("ld.lld")),
        "AR=" + str(Path(cc).with_name("llvm-ar")),
        "STRIP=" + str(Path(cc).with_name("llvm-strip")),
        "busybox",
    ],
    cwd=bb,
    env=env,
    check=True,
)

stamp.write_text(signature)
