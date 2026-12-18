"""Single source of truth for module load bases and file list.

Both the code generators and the build scripts import this, so the guest
addresses baked into the generated function table always match the bases the
runtime loader maps the images at.
"""

# Module files relative to the game root, in load order.
MODULES = [
    "Enclave.exe",
    "MSystem.dll",
    "MCCDyn.dll",
    "MXR.dll",
    "Sbz1/GameClasses.dll",
    "Sbz1/GameWorld.dll",
    "RndrGL.dll",
    "RndrD3D8.dll",
    "binkw32.dll",
]

# All Starbreeze DLLs prefer 0x10000000; give each its own 32 MiB slot.
BASES = {
    "Enclave.exe": 0x00400000,
    "MSystem.dll": 0x10000000,
    "MCCDyn.dll": 0x12000000,
    "MXR.dll": 0x14000000,
    "GameClasses.dll": 0x16000000,
    "GameWorld.dll": 0x18000000,
    "RndrGL.dll": 0x1A000000,
    "RndrD3D8.dll": 0x1C000000,
    "binkw32.dll": 0x30000000,
}

# guest layout shared with runtime/srec.h users
LAYOUT = {
    "thunk_base": 0x00E00000,
    "thunk_stride": 16,
    "guest_stack_top": 0x70000000,
    "guest_heap_base": 0x40000000,
    "guest_heap_size": 0x10000000,   # 256 MiB
}


def module_base(path):
    """Assigned guest base for a module path (file name is what matters)."""
    short = path.split("/")[-1].split("\\")[-1]
    return BASES[short]


def module_prefix(path):
    """C symbol prefix used for a module's generated functions."""
    short = path.split("/")[-1].split("\\")[-1].rsplit(".", 1)[0]
    return "f_" + short.lower()