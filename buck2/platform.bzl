def _exec_platform_impl(ctx: AnalysisContext) -> list[Provider]:
    platform = ExecutionPlatformInfo(
        label = ctx.label.raw_target(),
        configuration = ctx.attrs.platform[PlatformInfo].configuration,
        executor_config = CommandExecutorConfig(
            local_enabled = True,
            remote_enabled = False,
            remote_cache_enabled = ctx.attrs.remote_cache,
            allow_cache_uploads = ctx.attrs.remote_cache,
            network_access = ctx.attrs.network_access,
            remote_execution_use_case = "buck2-default",
        ),
    )
    return [
        DefaultInfo(),
        platform,
        ctx.attrs.platform[PlatformInfo],
        ExecutionPlatformRegistrationInfo(platforms = [platform]),
    ]

exec_platform = rule(
    impl = _exec_platform_impl,
    attrs = {
        "network_access": attrs.enum(["all", "none"], default = "all"),
        "platform": attrs.dep(providers = [PlatformInfo]),
        "remote_cache": attrs.bool(default = False),
    },
)
