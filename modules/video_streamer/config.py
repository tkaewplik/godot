def can_build(env, platform):
    # Requires the RenderingDevice backend (Vulkan / D3D12 / Metal).
    return not env["disable_3d"]


def configure(env):
    pass
