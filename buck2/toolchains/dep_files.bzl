load("@prelude//cxx:cxx_toolchain_types.bzl", "CxxPlatformInfo", "CxxToolchainInfo")

def _impl(ctx: AnalysisContext) -> list[Provider]:
    base = ctx.attrs.base[CxxToolchainInfo]
    fields = {field: getattr(base, field) for field in dir(base) if field != "to_json"}
    return [
        DefaultInfo(),
        CxxToolchainInfo(**(fields | {"allow_dep_file_cache_upload": True})),
        ctx.attrs.base[CxxPlatformInfo],
    ]

# Compiles also store which headers they read, for a build in which only other headers changed. The
# prelude's system_cxx_toolchain has no setting for that.
cxx_toolchain_with_dep_files = rule(
    impl = _impl,
    attrs = {"base": attrs.toolchain_dep(providers = [CxxToolchainInfo, CxxPlatformInfo])},
    is_toolchain_rule = True,
)
