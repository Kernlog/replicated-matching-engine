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

# For code that needs Linux or its standard library; elsewhere //... skips it and its dependents.
LINUX_ONLY = select({
    "DEFAULT": ["prelude//:none"],
    "prelude//os:linux": [],
})

# For code that replaces operator new, as the sanitizers do themselves.
NO_SANITIZERS = select({
    "DEFAULT": [],
    "//buck2:mode-asan": ["prelude//:none"],
    "//buck2:mode-fuzz": ["prelude//:none"],
    "//buck2:mode-tsan": ["prelude//:none"],
})

def rme_cxx_library(name, **kwargs):
    native.cxx_library(name = name, archive_allow_cache_upload = True, **(_COMMON | kwargs))

def rme_cxx_binary(name, **kwargs):
    native.cxx_binary(name = name, **(_COMMON | kwargs))
