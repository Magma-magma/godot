"""Identify the bundled Vulkan shader compiler and bytecode format independently of the Git revision."""

import hashlib
from pathlib import Path

import methods


def compiler_digest(env):
    root = Path(env.Dir("#").abspath)
    files = [
        "modules/glslang/SCsub",
        "servers/rendering/renderer_rd/shader_cache_builders.py",
        "servers/rendering/rendering_device_commons.h",
        "servers/rendering/renderer_rd/shader_rd.cpp",
        "servers/rendering/renderer_rd/shader_rd.h",
        "servers/rendering/rendering_shader_container.cpp",
        "servers/rendering/rendering_shader_container.h",
        "drivers/vulkan/rendering_shader_container_vulkan.cpp",
        "drivers/vulkan/rendering_shader_container_vulkan.h",
        "thirdparty/misc/smolv.cpp",
        "thirdparty/misc/smolv.h",
    ]
    for directory in ("modules/glslang", "thirdparty/glslang", "thirdparty/spirv-headers", "thirdparty/spirv-reflect"):
        for path in (root / directory).rglob("*"):
            if path.suffix in {".c", ".cpp", ".h", ".hpp", ".hpp11", ".inc", ".inl"} and ".gen." not in path.name:
                files.append(path.relative_to(root).as_posix())
    # Use a value dependency. The C++ scanner would follow shader_rd.cpp back to its generated header.
    digest = hashlib.sha256()
    for name in sorted(files):
        digest.update(name.encode("utf-8") + b"\0")
        digest.update(hashlib.sha256((root / name).read_bytes()).digest())
    return digest.hexdigest()


def make_version(target, source, env):
    with methods.generated_wrapper(str(target[0])) as file:
        fingerprint = source[0].read()
        if fingerprint:
            file.write(f'#define VULKAN_SHADER_COMPILER_HASH "{fingerprint}"\n')
