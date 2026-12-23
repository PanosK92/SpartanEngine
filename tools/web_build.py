# Copyright(c) 2015-2026 Panos Karabelas
# Licensed under the Spartan Engine License. See license.md in the repository root.
# https://github.com/PanosK92/SpartanEngine/blob/master/license.md
# Commercial use requires written permission and negotiated payment terms.

# builds spartan for the browser, webgpu through emscripten
#   python tools/web_build.py deps    fetches and builds the wasm dependencies into third_party/libraries/web
#   python tools/web_build.py engine  compiles and links web/spartan.html
#   python tools/web_build.py serve   serves web on http://localhost:8080
#   python tools/web_build.py all     deps, engine, then serve
# needs emsdk (EMSDK or ~/emsdk), cmake, ninja and git

import argparse
import base64
import http.server
import os
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request
import zipfile
from pathlib import Path

ROOT      = Path(__file__).resolve().parent.parent
THIRD     = ROOT / "third_party"
DEPS_SRC  = Path(os.environ.get("SPARTAN_WEB_DEPS", Path.home() / "spartan_web_deps"))
LIB_DIR   = THIRD / "libraries" / "web"
BUILD_DIR = ROOT / "build" / "web"
OUT_DIR   = ROOT / "web"

PHYSX_REPO     = "https://github.com/NVIDIA-Omniverse/PhysX.git"
PHYSX_REF      = "b97365c6ddb32fda8469bc788ec18024862b0368" # 5.12, the commit third_party/physx headers come from
ASSIMP_REPO    = "https://github.com/assimp/assimp.git"
ASSIMP_REF     = "v6.0.5"
FREEIMAGE_URL  = "https://downloads.sourceforge.net/project/freeimage/Source%20Distribution/3.18.0/FreeImage3180.zip"

IS_WINDOWS = os.name == "nt"

# flags every translation unit shares, the dependencies have to agree with the engine on these
# emscripten lowers the avx2 and fma the engine math is written in onto wasm simd128
COMMON_FLAGS = ["-O2", "-msimd128", "-mavx2", "-mfma", "-fwasm-exceptions", "-DNDEBUG"]


def emsdk_dir():
    candidates = [os.environ.get("EMSDK"), str(Path.home() / "emsdk")]
    for candidate in candidates:
        if candidate and (Path(candidate) / "upstream" / "emscripten").is_dir():
            return Path(candidate)
    sys.exit("emsdk not found, set EMSDK or install it to ~/emsdk")


def tool(name):
    directory = emsdk_dir() / "upstream" / "emscripten"
    if IS_WINDOWS:
        # newer emsdk ships exe launchers, older ones bat files
        for extension in (".exe", ".bat"):
            if (directory / (name + extension)).is_file():
                return str(directory / (name + extension))
    return str(directory / name)


def ninja_exe():
    found = shutil.which("ninja")
    if not found and IS_WINDOWS:
        for candidate in (Path(os.environ.get("APPDATA", "")) / "Python").glob("*/Scripts/ninja.exe"):
            found = str(candidate)
    if not found:
        sys.exit("ninja not found, pip install ninja")
    return found


def environment():
    env = os.environ.copy()
    emsdk = emsdk_dir()
    env["EMSDK"] = str(emsdk)
    env["EM_CONFIG"] = str(emsdk / ".emscripten")
    node = sorted((emsdk / "node").glob("*/bin"))
    python = sorted((emsdk / "python").glob("*"))
    paths = [str(emsdk), str(emsdk / "upstream" / "emscripten")]
    if node:
        paths.append(str(node[-1]))
    if python and IS_WINDOWS:
        env["EMSDK_PYTHON"] = str(python[-1] / "python.exe")
    env["PATH"] = os.pathsep.join(paths + [str(Path(ninja_exe()).parent), env.get("PATH", "")])
    return env


def run(command, cwd=None):
    print(">", " ".join(str(c) for c in command), flush=True)
    subprocess.check_call([str(c) for c in command], cwd=cwd, env=environment())


def git_checkout(repo, ref, destination):
    if destination.is_dir():
        return
    # init and fetch instead of clone so ref can be a commit as well as a tag or branch
    run(["git", "init", "--quiet", destination])
    run(["git", "-C", destination, "fetch", "--depth", "1", repo, ref])
    run(["git", "-C", destination, "checkout", "--quiet", "FETCH_HEAD"])


def download_freeimage():
    destination = DEPS_SRC / "freeimage_src"
    if destination.is_dir():
        return destination
    archive = DEPS_SRC / "freeimage.zip"
    if not archive.is_file():
        print("> downloading", FREEIMAGE_URL, flush=True)
        urllib.request.urlretrieve(FREEIMAGE_URL, archive)
    with zipfile.ZipFile(archive) as zip_file:
        zip_file.extractall(destination)
    return destination


# ninja writer, one file drives the dependencies and the engine so a rebuild only touches what changed
class Ninja:
    def __init__(self):
        self.lines = []

    def escape(self, value):
        return str(value).replace("$", "$$").replace(" ", "$ ").replace(":", "$:")

    def path(self, value):
        return self.escape(Path(value).as_posix())

    def rule(self, name, command, **kwargs):
        self.lines.append(f"rule {name}")
        self.lines.append(f"  command = {command}")
        for key, value in kwargs.items():
            self.lines.append(f"  {key} = {value}")
        self.lines.append("")

    def build(self, outputs, rule, inputs, implicit=None, variables=None):
        outputs = " ".join(self.path(o) for o in outputs)
        inputs = " ".join(self.path(i) for i in inputs)
        line = f"build {outputs}: {rule} {inputs}"
        if implicit:
            line += " | " + " ".join(self.path(i) for i in implicit)
        self.lines.append(line)
        for key, value in (variables or {}).items():
            self.lines.append(f"  {key} = {value}")

    def write(self, path):
        path.parent.mkdir(parents=True, exist_ok=True)
        content = "\n".join(self.lines) + "\n"
        if not path.is_file() or path.read_text() != content:
            path.write_text(content)


def quote(flag):
    flag = str(flag)
    if " " in flag or "\\" in flag:
        flag = flag.replace("\\", "/")
    if " " in flag:
        return '"' + flag + '"'
    return flag


def flags_string(flags):
    return " ".join(quote(f) for f in flags).replace("$", "$$")


def add_library(ninja, name, sources, flags, object_root):
    objects = []
    flag_text = flags_string(flags)
    for source in sources:
        source = Path(source)
        try:
            relative = source.relative_to(ROOT)
        except ValueError:
            relative = source.relative_to(DEPS_SRC)
        obj = object_root / name / relative.with_suffix(relative.suffix + ".o")
        rule = "cc" if source.suffix == ".c" else "cxx"
        ninja.build([obj], rule, [source], variables={"flags": flag_text})
        objects.append(obj)
    library = LIB_DIR / f"lib{name}.a"
    ninja.build([library], "ar", objects)
    return library


def write_rules(ninja):
    rsp = "$out.rsp"
    ninja.rule("cc", f"{quote(tool('emcc'))} -MD -MF $out.d @{rsp} -c $in -o $out", depfile="$out.d", deps="gcc", rspfile=rsp, rspfile_content="$flags", description="cc $in")
    ninja.rule("cxx", f"{quote(tool('em++'))} -MD -MF $out.d @{rsp} -c $in -o $out", depfile="$out.d", deps="gcc", rspfile=rsp, rspfile_content="$flags", description="c++ $in")
    ninja.rule("pch", f"{quote(tool('em++'))} -MD -MF $out.d @{rsp} -x c++-header $in -o $out", depfile="$out.d", deps="gcc", rspfile=rsp, rspfile_content="$flags", description="pch $in")
    ninja.rule("ar", f"{quote(tool('emar'))} rcs $out @$out.rsp", rspfile="$out.rsp", rspfile_content="$in", description="ar $out")
    ninja.rule("link", f"{quote(tool('em++'))} @$out.rsp -o $out", rspfile="$out.rsp", rspfile_content="$in $flags", description="link $out", pool="console")


# dependencies -----------------------------------------------------------------------------------

LUAU_INCLUDES = [THIRD / "luau" / module / "include" for module in ("VM", "Compiler", "Common", "Ast", "Bytecode")]


def luau_library(ninja, object_root):
    sources = sorted((THIRD / "luau").rglob("*.cpp"))
    flags = COMMON_FLAGS + ["-std=c++20", "-w", "-fno-math-errno"] + ["-I" + str(d) for d in LUAU_INCLUDES]
    return add_library(ninja, "luau", sources, flags, object_root)


def meshoptimizer_library(ninja, object_root):
    sources = sorted((THIRD / "meshoptimizer").rglob("*.cpp"))
    return add_library(ninja, "meshoptimizer", sources, COMMON_FLAGS + ["-std=c++17", "-w"], object_root)


def patch(path, old, new):
    text = path.read_text(encoding="utf-8", errors="surrogateescape")
    if new in text:
        return
    if old not in text:
        sys.exit(f"can't patch {path}, '{old[:60]}' is gone")
    path.write_text(text.replace(old, new, 1), encoding="utf-8", errors="surrogateescape")


# physx knows emscripten but hasn't been built for it in a while
def patch_physx(physx):
    patch(physx / "include" / "foundation" / "PxMath.h", "#if (PX_LINUX_FAMILY && !PX_ARM_FAMILY)\n// Force", "#if (PX_LINUX_FAMILY && !PX_ARM_FAMILY && !PX_EMSCRIPTEN)\n// Force")
    patch(physx / "source" / "foundation" / "unix" / "FdUnixThread.cpp", "#if (PX_ARM || PX_A64)\n\t__asm__ __volatile__(\"yield\");", "#if PX_EMSCRIPTEN\n#elif (PX_ARM || PX_A64)\n\t__asm__ __volatile__(\"yield\");")
    patch(physx / "source" / "foundation" / "FdTempAllocator.cpp", "PxHighestSetBit(PxU32(size) + sizeof(Chunk) - 1)", "PxHighestSetBit(PxU32(size + sizeof(Chunk) - 1))")
    patch(physx / "source" / "foundation" / "unix" / "FdUnixMutex.cpp", "#if PX_LINUX\n\tpthread_mutexattr_setprotocol", "#if PX_LINUX && !PX_EMSCRIPTEN\n\tpthread_mutexattr_setprotocol")


def physx_library(ninja, object_root):
    physx = DEPS_SRC / "physx_src" / "physx"
    patch_physx(physx)
    source_root = physx / "source"
    modules = [
        "foundation", "common", "geomutils", "physx", "lowlevel", "lowlevelaabb", "lowleveldynamics",
        "simulationcontroller", "scenequery", "task", "immediatemode", "physxextensions", "physxvehicle",
        "physxcharacterkinematic", "physxmetadata"
    ]
    sources = []
    include_dirs = {physx / "include"}
    for module in modules:
        for source in sorted((source_root / module).rglob("*.cpp")):
            parts = {p.lower() for p in source.relative_to(source_root).parts}
            if "windows" in parts or "gpu" in parts:
                continue
            sources.append(source)
    for header in source_root.rglob("*.h"):
        parts = {p.lower() for p in header.relative_to(source_root).parts}
        if "windows" in parts or any(p.startswith("gpu") or p == "cudamanager" for p in parts):
            continue
        include_dirs.add(header.parent)
    # physx includes headers by module relative paths as well as by name
    for module in modules + ["pvd", "filebuf", "fastxml"]:
        include_dirs.add(source_root / module)
        include_dirs.add(source_root / module / "include")
        include_dirs.add(source_root / module / "src")
    include_dirs.add(source_root / "physxextensions" / "src" / "serialization" / "File")
    flags = COMMON_FLAGS + [
        "-std=c++14", "-fno-rtti", "-w",
        "-DPX_PHYSX_STATIC_LIB", "-DPX_SUPPORT_PVD=0", "-DPX_SUPPORT_OMNI_PVD=0", "-DDISABLE_CUDA_PHYSX", "-DPX_SUPPORT_GPU_PHYSX=0",
        "-DPX_COOKING", "-DPX_PHYSX_CORE_EXPORTS", "-DPX_PHYSX_COMMON_EXPORTS", "-DPX_PHYSX_FOUNDATION_EXPORTS"
    ] + ["-I" + str(d) for d in sorted(include_dirs) if d.is_dir()]
    return add_library(ninja, "physx", sources, flags, object_root)


def freeimage_library(ninja, object_root):
    root = download_freeimage() / "FreeImage" / "Source"
    # these need libraries the browser build doesn't carry, their ids stay registered through stubs in freeimage_web_stubs.cpp
    excluded_plugins = {"PluginTIFF", "PluginG3", "PluginEXR", "PluginJ2K", "PluginJP2", "PluginRAW", "PluginWebP", "PluginJXR"}
    sources = []
    for source in sorted((root / "FreeImage").glob("*.cpp")):
        if source.stem in excluded_plugins:
            continue
        sources.append(source)
    sources += [s for s in sorted((root / "Metadata").glob("*.cpp")) if s.stem != "XTIFF"]
    sources += sorted((root / "FreeImageToolkit").glob("*.cpp"))
    jpeg_excluded = {"ansi2knr", "cdjpeg", "cjpeg", "ckconfig", "djpeg", "example", "jmemansi", "jmemdos", "jmemmac", "jmemname", "jpegtran", "rdjpgcom", "wrjpgcom", "rdbmp", "rdgif", "rdppm", "rdrle", "rdtarga", "rdswitch", "rdcolmap", "wrbmp", "wrgif", "wrppm", "wrrle", "wrtarga", "transupp"}
    sources += [s for s in sorted((root / "LibJPEG").glob("*.c")) if s.stem not in jpeg_excluded]
    png_excluded = {"example", "pngtest"}
    sources += [s for s in sorted((root / "LibPNG").glob("*.c")) if s.stem not in png_excluded]
    zlib_excluded = {"example", "minigzip"}
    sources += [s for s in sorted((root / "ZLib").glob("*.c")) if s.stem not in zlib_excluded]
    sources.append(ROOT / "tools" / "web" / "freeimage_web_stubs.cpp")
    flags = COMMON_FLAGS + [
        "-w", "-DFREEIMAGE_LIB", "-DZ_HAVE_UNISTD_H", "-DOPJ_STATIC", "-DNO_LCMS", "-DDISABLE_PERF_MEASUREMENT", "-D__ANSI__", "-DPNG_ARM_NEON_OPT=0", "-DPNG_INTEL_SSE_OPT=0",
        "-I" + str(root), "-I" + str(root / "ZLib"), "-I" + str(root / "LibJPEG"), "-I" + str(root / "LibPNG"), "-I" + str(root / "FreeImage"), "-I" + str(root / "Metadata")
    ]
    objects_flags = flags + ["-std=c++14"]
    library_objects = []
    c_flags = flags_string(flags)
    cxx_flags = flags_string(objects_flags)
    for source in sources:
        try:
            relative = source.relative_to(ROOT)
        except ValueError:
            relative = source.relative_to(DEPS_SRC)
        obj = object_root / "freeimage" / relative.with_suffix(relative.suffix + ".o")
        if source.suffix == ".c":
            ninja.build([obj], "cc", [source], variables={"flags": c_flags})
        else:
            ninja.build([obj], "cxx", [source], variables={"flags": cxx_flags})
        library_objects.append(obj)
    library = LIB_DIR / "libfreeimage.a"
    ninja.build([library], "ar", library_objects)
    return library


def build_assimp():
    library = LIB_DIR / "libassimp.a"
    if library.is_file():
        return library
    source = DEPS_SRC / "assimp_src"
    build = BUILD_DIR / "assimp"
    run([
        tool("emcmake"), "cmake", "-S", source, "-B", build, "-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=" + ninja_exe(),
        "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_SHARED_LIBS=OFF", "-DASSIMP_BUILD_TESTS=OFF", "-DASSIMP_BUILD_ASSIMP_TOOLS=OFF",
        "-DASSIMP_BUILD_SAMPLES=OFF", "-DASSIMP_BUILD_ZLIB=ON", "-DASSIMP_WARNINGS_AS_ERRORS=OFF", "-DASSIMP_INSTALL=OFF",
        "-DASSIMP_BUILD_ALL_EXPORTERS_BY_DEFAULT=OFF", "-DASSIMP_NO_EXPORT=ON",
        # poly2tri leans on <ostream> arriving transitively, which current libc++ no longer does
        "-DCMAKE_C_FLAGS=" + " ".join(COMMON_FLAGS), "-DCMAKE_CXX_FLAGS=" + " ".join(COMMON_FLAGS + ["-include", "ostream"])
    ])
    run(["cmake", "--build", build, "--parallel"])
    LIB_DIR.mkdir(parents=True, exist_ok=True)
    built = next(build.rglob("libassimp*.a"))
    shutil.copy2(built, library)
    zlib = next(build.rglob("libzlibstatic*.a"), None)
    if zlib:
        shutil.copy2(zlib, LIB_DIR / "libzlibstatic.a")
    # config.h is generated, the engine needs the matching one
    config = next(build.rglob("config.h"))
    shutil.copy2(config, LIB_DIR / "assimp_config.h")
    return library


def fetch_dependencies():
    DEPS_SRC.mkdir(parents=True, exist_ok=True)
    git_checkout(PHYSX_REPO, PHYSX_REF, DEPS_SRC / "physx_src")
    git_checkout(ASSIMP_REPO, ASSIMP_REF, DEPS_SRC / "assimp_src")
    download_freeimage()


# engine -----------------------------------------------------------------------------------------

def engine_sources():
    source = ROOT / "source"
    excluded_dirs = [
        source / "runtime",
        source / "rhi" / "d3d12", source / "rhi" / "vulkan", source / "rhi" / "metal",
        source / "build" / "unity" / "d3d12", source / "build" / "unity" / "vulkan", source / "build" / "unity" / "metal",
    ]
    sources = []
    for path in sorted(source.rglob("*.cpp")):
        if any(excluded in path.parents for excluded in excluded_dirs):
            continue
        if path.name == "pch.cpp":
            continue
        sources.append(path)
    batched = set()
    for batch in sources:
        if batch.name.endswith(".unity.cpp"):
            for member in re.findall(r'^#include "([^"]+\.cpp)"', batch.read_text(encoding="utf-8"), re.MULTILINE):
                batched.add((batch.parent / member).resolve())
    sources = [path for path in sources if path.resolve() not in batched]
    def compile_priority(path):
        rel = path.relative_to(source).as_posix()
        if rel.startswith("scripting/scripting"):
            return (0, rel)
        if rel == "rendering/renderer.cpp" or rel.startswith("mcp/mcp_commands") or rel.startswith("editor/mcp/mcp_assistant"):
            return (1, rel)
        if rel.startswith("world/") or rel.startswith("editor/widgets/properties") or rel.startswith("editor/imgui/source/imgui"):
            return (2, rel)
        return (3, rel)
    sources.sort(key=compile_priority)
    recast = THIRD / "recast"
    third = sorted(recast.rglob("*.cpp"))
    third += [THIRD / "lz4" / "lz4.c", THIRD / "astronomy" / "astronomy.c", THIRD / "mimalloc" / "src" / "static.c"]
    third += [ROOT / "tools" / "web" / "web_libc.cpp"]
    return sources, third


def lzma_sources():
    root = THIRD / "lzma_sdk"
    unity_cpp = [
        "unity_cpp_common_win",
        "unity_cpp_7zip_common",
        "unity_cpp_7zip_7z",
        "unity_cpp_7zip_compress",
        "create_object",
        "archive_create",
        "archive_extract",
        "file_sha256"
    ]
    c = ["7zStream", "Alloc", "Bcj2", "Bcj2Enc", "Bra", "Bra86", "BraIA64", "CpuArch", "Delta", "LzFind", "LzFindMt", "LzFindOpt", "Lzma2Dec", "Lzma2DecMt", "Lzma2Enc", "LzmaDec", "LzmaEnc", "MtCoder", "MtDec", "SwapBytes", "Threads", "7zCrc", "7zCrcOpt", "7zAlloc", "7zBuf", "7zFile", "7zDec", "7zArcIn", "Sha256", "Sha256Opt"]
    files = []
    files += [root / "spartan" / f"{f}.cpp" for f in unity_cpp]
    files += [root / "C" / f"{f}.c" for f in c]
    return files, root


def engine_include_dirs():
    source = ROOT / "source"
    return [
        source, source / "core", source / "editor",
        THIRD / "assimp", THIRD / "physx", THIRD / "physx" / "physx", THIRD / "free_image",
        THIRD / "renderdoc", THIRD / "meshoptimizer", THIRD / "dxc", THIRD / "openxr",
        *LUAU_INCLUDES, THIRD / "spirv_cross", THIRD / "lzma_sdk" / "spartan",
        THIRD / "recast" / "Recast" / "Include", THIRD / "recast" / "Detour" / "Include", THIRD / "recast" / "DetourCrowd" / "Include",
        THIRD / "mimalloc" / "include"
    ]


PORT_FLAGS = ["--use-port=sdl3", "--use-port=emdawnwebgpu", "-sUSE_FREETYPE=1", "-sUSE_ZLIB=1"]


def extra_includes():
    # sdl comes from the emscripten port, the vendored headers would shadow it, only the single header decoders it carries over come along
    directory = BUILD_DIR / "include"
    (directory / "SDL3").mkdir(parents=True, exist_ok=True)
    for header in (THIRD / "sdl" / "SDL3").glob("*.h"):
        if not header.name.startswith("SDL"):
            shutil.copy2(header, directory / "SDL3" / header.name)
    return directory


def write_engine(ninja, object_root, libraries):
    sources, third = engine_sources()
    # xxhash takes emscripten's neon shim for real neon and includes it inside extern c, sse2 lowers onto simd128 the same way
    defines = ["-DAPI_GRAPHICS_WEBGPU", "-DDEVELOPMENT", "-DPX_PHYSX_STATIC_LIB", "-DPX_SUPPORT_PVD=0", "-DPX_SUPPORT_OMNI_PVD=0", "-DFREEIMAGE_LIB", "-DXXH_VECTOR=1"]
    includes = ["-I" + str(d) for d in engine_include_dirs() + [extra_includes()]]
    base = COMMON_FLAGS + PORT_FLAGS + defines + includes
    cxx = base + ["-std=c++20", "-Wno-everything"]

    pch_source = ROOT / "source" / "core" / "pch.h"
    pch = object_root / "engine" / "pch.h.pch"
    ninja.build([pch], "pch", [pch_source], variables={"flags": flags_string(cxx)})

    objects = []
    engine_flags = flags_string(cxx + ["-include-pch", str(pch)])
    for source in sources:
        relative = source.relative_to(ROOT)
        obj = object_root / "engine" / relative.with_suffix(".o")
        ninja.build([obj], "cxx", [source], implicit=[pch], variables={"flags": engine_flags})
        objects.append(obj)

    third_c = flags_string(base + ["-w"])
    third_cxx = flags_string(cxx + ["-w"])
    for source in third:
        relative = source.relative_to(ROOT)
        obj = object_root / "engine" / relative.with_suffix(relative.suffix + ".o")
        ninja.build([obj], "cc" if source.suffix == ".c" else "cxx", [source], variables={"flags": third_c if source.suffix == ".c" else third_cxx})
        objects.append(obj)

    lzma_files, lzma_root = lzma_sources()
    lzma_flags = base + ["-w", "-DZ7_NO_CRYPTO", "-DZ7_ST", "-I" + str(lzma_root), "-I" + str(lzma_root / "C"), "-I" + str(lzma_root / "CPP"), "-I" + str(lzma_root / "spartan")]
    for source in lzma_files:
        relative = source.relative_to(ROOT)
        obj = object_root / "engine" / relative.with_suffix(relative.suffix + ".o")
        flags = lzma_flags + (["-std=c++20"] if source.suffix == ".cpp" else [])
        ninja.build([obj], "cc" if source.suffix == ".c" else "cxx", [source], variables={"flags": flags_string(flags)})
        objects.append(obj)

    shell = BUILD_DIR / "shell.html"
    data = BUILD_DIR / "spartan.data.stamp"
    # lz4 keeps the package small, models and shaders are text and static hosts cap file sizes (github pages at 100 MB)
    link_flags = COMMON_FLAGS + PORT_FLAGS + [
        "-sLZ4=1", "-sALLOW_MEMORY_GROWTH=1", "-sINITIAL_MEMORY=128MB", "-sMAXIMUM_MEMORY=2GB", "-sSTACK_SIZE=16MB",
        "-sENVIRONMENT=web", "-sEXIT_RUNTIME=0", "-sASSERTIONS=1", "-sFORCE_FILESYSTEM=1", "-sEXPORTED_RUNTIME_METHODS=FS",
        "-sDEFAULT_LIBRARY_FUNCS_TO_INCLUDE=$Browser,$UTF8ToString,$WebGPU",
        "-sEXPORTED_FUNCTIONS=_main,_emwgpuCreateAdapter,_emwgpuCreateDevice,_emwgpuCreateQueue",
        "--shell-file", str(shell), "--preload-file", str(BUILD_DIR / "root") + "@/"
    ]
    output = OUT_DIR / "spartan.html"
    ninja.build([output], "link", objects + libraries, implicit=[shell, data], variables={"flags": flags_string(link_flags)})
    return output


# data -------------------------------------------------------------------------------------------

def stage_data(world, shader_cache, game):
    # Mount one tree at / so browser and desktop resolve the same project-relative paths.
    root = BUILD_DIR / "root"
    if root.is_dir():
        shutil.rmtree(root)
    source = ROOT / "data"
    ignore = shutil.ignore_patterns("*.pdb", "*.dll", "*.exe", "intro.mp4", "__pycache__", "generated_cache", "sources")
    shutil.copytree(source, root / "data", ignore=ignore)
    if shader_cache.is_dir():
        shutil.copytree(shader_cache, root / "cache" / "shaders" / "webgpu")
    else:
        print("warning: no webgpu shader cache, run the desktop webgpu build once so the browser has shaders", flush=True)
    if world:
        if Path(world).name != world or Path(world).suffix != ".world":
            raise ValueError("--world needs a filename under worlds/")
        world_path = ROOT / "worlds" / world
        (root / "worlds").mkdir()
        shutil.copy2(world_path, root / "worlds" / world)
        assets = Path() if world_path.stem == "game" else Path("resources") / world_path.stem
        scripts = assets / "scripts"
        if (ROOT / scripts).is_dir():
            shutil.copytree(ROOT / scripts, root / scripts, ignore=ignore)
        companions = [Path("timelines") / (world_path.stem + ".xml"), assets / "terrain" / "terrain_sculpt.bin"]
        model_folders = set()
        for path in project_references(world_path, ROOT / scripts, companions):
            source_path = ROOT / path
            target_path = root / path
            if source_path.suffix.lower() in MODEL_EXTENSIONS:
                # Keep external buffers, textures and web variants alongside the imported model.
                if path.parent not in model_folders:
                    shutil.copytree(source_path.parent, target_path.parent, ignore=ignore, dirs_exist_ok=True)
                    model_folders.add(path.parent)
            else:
                target_path.parent.mkdir(parents=True, exist_ok=True)
                variant = source_path.with_suffix(".web" + source_path.suffix)
                shutil.copy2(variant if variant.is_file() else source_path, target_path)
    # name.web.ext is the lighter browser copy of name.ext (tools/web/make_web_variant.py), it ships under the original name
    for variant in sorted(root.rglob("*.web.*")):
        original = variant.with_name(variant.name.replace(".web.", ".", 1))
        variant.replace(original)
        print(f"packaging the web variant of {original.relative_to(root).as_posix()}", flush=True)
    if game:
        start_world = "worlds/" + Path(world).name
        (root / "game.xml").write_text(f'<?xml version="1.0"?>\n<Game name="Spartan Engine" start_world="{start_world}">\n  <Window mode="maximized" />\n</Game>\n', encoding="utf-8")
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    # wasm can't load from file://, the package carries its own server
    write_if_changed(OUT_DIR / "serve.py", (ROOT / "tools" / "web" / "serve.py").read_text(encoding="utf-8"))
    shell = (ROOT / "tools" / "web" / "shell.html").read_text(encoding="utf-8")
    # The loading screen appears before the browser has downloaded spartan.data.
    logo = base64.b64encode((source / "spartan_engine_shield.png").read_bytes()).decode("ascii")
    shell = shell.replace("SPARTAN_LOGO_PNG", logo)
    # a game loads its start world itself, passing --world as well would load it twice
    write_if_changed(BUILD_DIR / "shell.html", shell.replace("SPARTAN_DEFAULT_WORLD", "worlds/" + Path(world).name if world and not game else ""))
    # copy2 preserves modification times, including edits that leave a file the same size.
    staged = sorted(f"{f.relative_to(root).as_posix()} {f.stat().st_size} {f.stat().st_mtime_ns}"
                    for f in root.rglob("*") if f.is_file() and f != root / "game.xml")
    write_if_changed(BUILD_DIR / "spartan.data.stamp", str(world) + (" game" if game else "") + "\n" + "\n".join(staged))


MODEL_EXTENSIONS = {".gltf", ".glb", ".obj", ".fbx", ".dae", ".blend"}
SCRIPT_EXTENSIONS = {".lua", ".luau"}
# Same project asset roots as source/resource/project_paths.h.
CONTENT_FOLDERS = {
    "atmosphere", "audio", "cars", "environment", "guardrail", "height_maps", "library", "locations", "materials",
    "meshes", "models", "music", "particles", "prefabs", "previews", "resources", "scripts", "surfaces",
    "terrain", "textures", "timelines", "trees", "wildlife",
}


def project_references(world_path, scripts, companions):
    # Only follow runtime asset paths. The desktop project root also contains the engine source and SDKs.
    pattern = re.compile(r"""["'](?:\./)?([a-z_]+/[^"'<>\r\n:*?]+?\.[a-zA-Z0-9]+)["']""")
    found = {path for path in companions if (ROOT / path).is_file()}
    pending = [world_path] + [ROOT / path for path in found if path.suffix == ".xml"]
    pending += sorted(p for p in scripts.rglob("*") if p.suffix.lower() in SCRIPT_EXTENSIONS and p.is_file())
    visited = set()
    while pending:
        file = pending.pop()
        if file in visited:
            continue
        visited.add(file)
        for match in pattern.findall(file.read_text(encoding="utf-8", errors="ignore").replace("\\", "/")):
            path = Path(match)
            if path.parts[0] not in CONTENT_FOLDERS or ".." in path.parts or path in found or not (ROOT / path).is_file():
                continue
            found.add(path)
            if path.suffix.lower() in SCRIPT_EXTENSIONS or path.suffix.lower() in {".xml", ".prefab", ".car"}:
                pending.append(ROOT / path)
    for match in sorted(found):
        print(f"packaging {match}", flush=True)
    return sorted(found)


def write_if_changed(path, text):
    if not path.is_file() or path.read_text(encoding="utf-8") != text:
        path.write_text(text, encoding="utf-8")


# commands ---------------------------------------------------------------------------------------

def generate(world, shader_cache, game):
    fetch_dependencies()
    build_assimp()
    ninja = Ninja()
    write_rules(ninja)
    object_root = BUILD_DIR / "obj"
    libraries = [
        luau_library(ninja, object_root),
        meshoptimizer_library(ninja, object_root),
        physx_library(ninja, object_root),
        freeimage_library(ninja, object_root),
        LIB_DIR / "libassimp.a",
    ]
    if (LIB_DIR / "libzlibstatic.a").is_file():
        libraries.append(LIB_DIR / "libzlibstatic.a")
    output = write_engine(ninja, object_root, libraries)
    ninja.build(["deps"], "phony", libraries)
    ninja.build(["engine"], "phony", [output])
    ninja.lines.append("default engine")
    ninja.write(BUILD_DIR / "build.ninja")
    stage_data(world, shader_cache, game)


def build(target, jobs):
    command = [ninja_exe(), "-C", BUILD_DIR, "-k", "0", target]
    if jobs:
        command += ["-j", str(jobs)]
    run(command)


class Handler(http.server.SimpleHTTPRequestHandler):
    def end_headers(self):
        # cross origin isolation keeps SharedArrayBuffer and high resolution timers available
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cache-Control", "no-store")
        super().end_headers()


def serve(port):
    Handler.extensions_map[".wasm"] = "application/wasm"
    os.chdir(OUT_DIR)
    print(f"serving {OUT_DIR} on http://localhost:{port}/spartan.html", flush=True)
    http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()


def main():
    parser = argparse.ArgumentParser(description="build spartan for the web")
    parser.add_argument("command", choices=["deps", "engine", "serve", "all"])
    parser.add_argument("--world", default="", help="world file under worlds/ to package, empty packages none")
    parser.add_argument("--shader-cache", type=Path, default=ROOT / "cache" / "shaders" / "webgpu", help="wgsl cache the desktop webgpu build wrote")
    parser.add_argument("--game", action="store_true", help="ship --world as a game, without the editor and in play mode from the start")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--jobs", type=int, default=0)
    args = parser.parse_args()
    if args.game and not args.world:
        parser.error("--game needs --world")

    if args.command in ("deps", "engine", "all"):
        generate(args.world, args.shader_cache, args.game)
    if args.command == "deps":
        build("deps", args.jobs)
    if args.command in ("engine", "all"):
        build("engine", args.jobs)
    if args.command in ("serve", "all"):
        serve(args.port)


if __name__ == "__main__":
    main()
