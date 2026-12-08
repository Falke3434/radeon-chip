/* AmigaOS bridge: use the already hardware-tested Cayman MC uploader.
 * Linux returns zero on success, the local helper returns 0 or 1. */
int ni_mc_load_microcode(struct radeon_device *rdev)
{
    if (!rdev || !rdev->rs || rdev->family != CHIP_CAYMAN || rdev->rs->shared)
        return -EINVAL;
    return radeon_cayman_mc_load(rdev->rs) < 0 ? -EINVAL : 0;
}
