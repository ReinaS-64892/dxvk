# DXVK-DFR runtime settings

On Proton/Wine the control reader opens `Z:\dev\shm\vrchat_dfr_settings` by default. `DXVK_GAZE_CONTROL_FILE` can point to a different Windows path for a particular game, or be set to `off` to use only environment variables. The gaze sample source remains `DXVK_GAZE_FILE` and defaults to `Z:\dev\shm\vrchat_dfr_gaze`.

Use `rs-patches-manager --dfr-settings enabled=on full-area=45 mid-area=65 format=97` to configure the shared endpoint. `enabled=off` disables DFR on the next render pass after the update. `reset` clears all overrides, and `key=default` removes an individual override. Settings remain in shared memory until cleared or removed and are shared by processes using the same endpoint. A single worker per DXVK process checks the endpoint every 100 ms. DXVK logs an accepted change as `GazeVRS: IPC updated`. Old GPU maps with a different settings revision are discarded, and full-rate shading is used until a matching upload is ready.

## ABI v1

The backing file is exactly 128 bytes. Use 32 aligned, little-endian, lock-free `uint32_t` words, with one publisher at a time using `flock`. Store a nonzero odd sequence in word 3 first, update the header and payload with sequentially consistent 32-bit atomic stores, then publish a nonzero even sequence in word 3. The reader accepts a packet only if the two sequence reads match and all selected fields are valid. A missing file restores environment defaults. A malformed or in-progress packet leaves the last valid settings in force.

| Words | Contents |
| --- | --- |
| 0–2 | `0x31434644` (`DFC1`), version `1`, size `128` |
| 3 | Sequence |
| 4 | Override mask. Bit `n` selects word `5+n` |
| 5–27 | Settings below, in order |
| 28–31 | Reserved, zero |

| Mask bit | Existing environment variable | Wire value |
| --- | --- | --- |
| 0 | `DXVK_GAZE_VRS` | 0/1 |
| 1–2 | `DXVK_GAZE_R1`, `DXVK_GAZE_R2` | IEEE 754 float, 0–10 of the shorter eye dimension |
| 3–4 | `DXVK_GAZE_FULL_AREA`, `DXVK_GAZE_MID_AREA` | Float, 0–100 percent or −1 to use the corresponding radius |
| 5 | `DXVK_GAZE_COARSE` / `DXVK_GAZE_MAXRATE` | Packed base-2 rate `(log2(width) << 2) \| log2(height)`, `UINT32_MAX` for auto |
| 6 | `DXVK_GAZE_MINSIZE` | Pixels, 0–32768 |
| 7–8 | `DXVK_GAZE_DEBUG`, `DXVK_GAZE_DOT` | 0/1 |
| 9 | `DXVK_GAZE_DOT_RADIUS` | Pixels, 1–1024 |
| 10 | `DXVK_GAZE_SAMPLES` | 0 for any, otherwise a power of two up to 64 |
| 11 | `DXVK_GAZE_FMT` | Vulkan format number, 0 for any |
| 12–13 | `DXVK_GAZE_SIZE` | Width and height in pixels, publish both bits together. Set both to 0 for automatic pass selection |
| 14 | `DXVK_GAZE_FAKE` | 0=off, 1=x, 2=y, 3=circle, 4=fixed, 5=grid |
| 15–16 | `DXVK_GAZE_FLIP_Y`, `DXVK_GAZE_SWAP_EYES` | 0/1 |
| 17–18 | `DXVK_GAZE_GAIN_Y`, `DXVK_GAZE_FIXED_Y` | Float, 0–16 and 0–1 respectively |
| 19–22 | `DXVK_GAZE_FLIPX_L`, `DXVK_GAZE_FLIPX_R`, `DXVK_GAZE_FLIPY_L`, `DXVK_GAZE_FLIPY_R` | 0/1 or `UINT32_MAX` to use source mirroring |
