_WARNINGS = [
    "-Wall",
    "-Wextra",
    "-Wpedantic",
    "-Wconversion",
    "-Wsign-conversion",
    "-Wshadow",
    "-Wnon-virtual-dtor",
    "-Wold-style-cast",
    "-Wimplicit-fallthrough",
    "-Werror",
]

# The prelude's C++ rules never upload to the cache unless the target asks.
_COMMON = {
    "allow_cache_upload": True,
    "compiler_flags": _WARNINGS,
    "visibility": ["PUBLIC"],
}

def rme_cxx_library(name, **kwargs):
    native.cxx_library(name = name, archive_allow_cache_upload = True, **(_COMMON | kwargs))

def rme_cxx_binary(name, **kwargs):
    native.cxx_binary(name = name, **(_COMMON | kwargs))
