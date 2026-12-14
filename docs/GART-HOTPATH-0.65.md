# Radeon 0.65 — deferred native 2D restoration

No RM ABI or resident version change. Firmware compression, GART aperture, four-IB reuse guard, DPM, UVD and resource heap policy remain as in 0.65-cache-ib-gart.

Linux model: the kernel never restores a "2D state" for anyone; whoever draws next emits its complete state. radeon.chip now does the same for every client command buffer on all Southern Islands chips. After a mesa.library IB the graphics ring gets the original GPU barrier, the IB, the coherency reset (CP_COHER_CNTL2) and the fence. The first native 2D operation (or a legacy IB) after it restores the complete original 2D state after the cross-owner barrier. Consecutive client IBs therefore run without a restore in between. A reset/reinitialization clears the deferred state flag.

Ring space: an operation that carries a pending restore asks for 512 + 256 dwords instead of 512. The restore size is measured at run time; the 5-second statistics line "step 3b" reports command buffers, restores and the largest restore, and "MORE THAN RESERVED" if the 256 dwords were ever exceeded (also logged once when it happens).

The earlier opt-in through a Mesa NOP marker (0xc0001000, 0x4d533265 after the 13-DWORD GFX6 epilogue, Pitcairn only) is no longer needed; any Mesa (including the official OS4Depot Mesa and 0.99.75-glapi-tls) gets the deferred restore. include/rchip/rm_defer_2d.h and its host test remain only as a parser reference.

Switch back to the restore after every command buffer: `ENV:radeon.chip/defer_2d = off` (read once after boot). Cayman keeps its own client-IB path.

Host tests: SI graphics source compilation; driver hostcheck SI. Native hardware ordering, mixed 2D/3D operation and performance are not verified in the host environment.
