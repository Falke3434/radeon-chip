# third_party/radeon -- Linux radeon register and state headers

Taken unchanged from the Linux radeon driver (`drivers/gpu/drm/radeon/`),
same tree as `third_party/atom/` (torvalds/linux master, commit
`4dce97c6c265`):

| File | Content | License |
|---|---|---|
| `sid.h` | Southern Islands registers and PM4 packets | MIT (AMD 2011) |
| `si_blit_shaders.h` | `si_default_state[]`, the default context state the CP is started with | MIT (AMD 2011) |

Used by `src/radeon/radeon_si_gfx.c` only.
