"""Build the pinned benchmark inputs and retain each translation unit's flags."""
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tarfile
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
TOOLCHAIN = BUILD / "toolchain/usr/lib"
LLVM = TOOLCHAIN / "llvm-14/bin"
ENV = dict(os.environ)
ENV["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, (
    str(TOOLCHAIN / "x86_64-linux-gnu"), ENV.get("LD_LIBRARY_PATH"))))
JOBS = int(ENV.get("JOBS", "6"))


def save(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n")


def run(command, *, cwd=None, env=ENV, log=None):
    if log is None:
        return subprocess.check_output(command, cwd=cwd, env=env, text=True)
    with log.open("a") as output:
        output.write(shlex.join(map(str, command)) + "\n")
        output.flush()
        result = subprocess.run(command, cwd=cwd, env=env, stdout=output,
                                stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f"Command failed ({result.returncode}); see {log}")


@dataclass
class Build:
    root: Path
    source: Path
    work: Path
    commands: list
    modules: list


def archive(name, recipe, work):
    downloads = BUILD / "downloads"
    downloads.mkdir(parents=True, exist_ok=True)
    cached = downloads / recipe["archive"]
    if not cached.is_file():
        temporary = cached.with_suffix(".part")
        with ZipFile(ROOT / "benchmarks" / f"{name}.zip") as bundle:
            with bundle.open(recipe["archive"]) as source, temporary.open("wb") as output:
                shutil.copyfileobj(source, output)
        if hashlib.sha256(temporary.read_bytes()).hexdigest() != recipe["sha256"]:
            temporary.unlink()
            raise RuntimeError(f"{name} download has the wrong SHA-256")
        temporary.replace(cached)
    if hashlib.sha256(cached.read_bytes()).hexdigest() != recipe["sha256"]:
        raise RuntimeError(f"{cached} has the wrong SHA-256")
    with tarfile.open(cached) as tar:
        tar.extractall(work, filter="data")
    return (work / recipe["archive_root"]).resolve()


def compile_bc(entry, output, log):
    # Use -g to preserve the correspondence between source lines and LLVM IR instructions
    run([*frontend_args(entry), "-O0", "-g", "-emit-llvm", "-c", "-o", output],
        cwd=entry["directory"], log=log)
    return output


def frontend_args(entry):
    command = iter(entry["arguments"])
    kept = []
    for word in command:
        if word in {"-MF", "-MQ", "-MT", "-MJ", "-o"}:
            next(command)
        elif word not in {"-c", "-MMD", "-MD", "-MP", "-emit-llvm"}:
            kept.append(word)
    return kept


def small(name, work, log):
    source = ROOT / "benchmarks/small" / name
    entry = dict(file=str(source), directory=str(source.parent),
                 arguments=[str(LLVM / "clang"), "-std=c11", source.name])
    bc = compile_bc(entry, work / f"{source.stem}.bc", log)
    return Build(source.parent, source.parent, work, [entry], [bc])


def libevent(source, work, log):
    config = work / "cmake"
    run(["cmake", "-S", source, "-B", config, "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
         "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_C_COMPILER={LLVM / 'clang'}",
         "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", "-DEVENT__LIBRARY_TYPE=STATIC",
         "-DEVENT__DISABLE_OPENSSL=ON", "-DEVENT__DISABLE_THREAD_SUPPORT=ON",
         "-DEVENT__DISABLE_SAMPLES=ON", "-DEVENT__DISABLE_TESTS=ON",
         "-DEVENT__DISABLE_BENCHMARK=ON"], log=log)
    commands = []
    for entry in json.loads((config / "compile_commands.json").read_text()):
        args = shlex.split(entry["command"])
        output = args[args.index("-o") + 1]
        if "CMakeFiles/event_core_static.dir/" in output:
            commands.append(dict(file=entry["file"], directory=entry["directory"], arguments=args))
    if not commands:
        raise RuntimeError("No event_core_static translation units found")
    modules = [compile_bc(entry, work / f"{i:04d}-{Path(entry['file']).stem}.bc", log)
               for i, entry in enumerate(commands)]
    linked = work / "event_core.bc"
    run([LLVM / "llvm-link", *modules, "-o", linked], log=log)
    return Build(work, source, work, commands, [linked])


def xen(source, work, log):
    source /= "xen"
    capture = work / "capture"
    env = dict(ENV, KALLGRAPH_CLANG=str(LLVM / "clang"), KALLGRAPH_CAPTURE_DIR=str(capture))
    command = ["make", "-C", source, "XEN_TARGET_ARCH=x86_64", "HOSTCC=gcc",
               f"CC={ROOT / 'experiments/capture-clang-bitcode.py'}"]
    run([*command, "defconfig"], env=env, log=log)
    run([*command, f"-j{JOBS}"], env=env, log=log)
    commands, modules = [], []
    for path in sorted(capture.glob("*.json")):
        record = json.loads(path.read_text())
        file = Path(record["source"])
        if not file.is_relative_to(source) or file.relative_to(source).parts[0] in {"scripts", "tools"}:
            continue
        if record["status"]:
            raise RuntimeError(f"Xen bitcode capture failed; see {path.with_suffix('.log')}")
        commands.append(dict(file=str(file), directory=record["cwd"], arguments=record["command"]))
        modules.append(Path(record["bitcode"]))
    if not modules:
        raise RuntimeError("No Xen translation units were captured")
    return Build(source, source, work, commands, modules)


def prepare(name, fixture=None):
    work = BUILD / "benchmarks" / name
    if fixture:
        work /= Path(fixture).stem
    work.mkdir(parents=True, exist_ok=True)
    cache = work / "build.json"
    if cache.is_file() and not fixture:
        data = json.loads(cache.read_text())
        if all(Path(module).is_file() for module in data["modules"]):
            return Build(Path(data["root"]), Path(data["source"]), work, data["commands"],
                         list(map(Path, data["modules"])))
    log = work / "build.log"
    if fixture:
        result = small(fixture, work, log)
    else:
        recipe = json.loads((ROOT / "benchmarks" / name / "release.json").read_text())
        source = archive(name, recipe, work)
        result = {"libevent": libevent, "xen": xen}[name](source, work, log)
    save(work / "compile_commands.json", result.commands)
    save(cache, dict(root=str(result.root), source=str(result.source),
                     commands=result.commands, modules=list(map(str, result.modules))))
    return result


def dependency_sets(build):
    def find(entry):
        output = run([*frontend_args(entry), "-MM", "-MT", "dependencies"],
                     cwd=entry["directory"])
        words = shlex.split(output.removeprefix("dependencies:").replace("\\\n", " "))
        return Path(entry["file"]).resolve(), {
            path for name in words
            if (path := (Path(entry["directory"]) / name).resolve()).is_relative_to(build.root)
        }

    with ThreadPoolExecutor(max_workers=JOBS) as pool:
        result = {}
        for file, deps in pool.map(find, build.commands):
            result.setdefault(file, set()).update(deps)
        return result
