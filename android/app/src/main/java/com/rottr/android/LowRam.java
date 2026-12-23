package com.rottr.android;

/**
 * lowram-v1 (issue #22): experimental Ultra-Low RAM profile for
 * 4 GB-class phones (reporter: Snapdragon 750G, 4 GB, OOM crashes
 * loading larger areas). Pure decision logic, host-tested; the
 * launcher/activity read totalMem and apply the launch overlay.
 *
 * Auto/On/Off, default Auto. Auto triggers only on a known total RAM
 * of at most 5 GiB (a 4 GB phone reports ~3.5-3.8 GiB after firmware
 * reservations; a 6 GB phone reports ~5.5 GiB and does not trigger).
 * Unknown RAM (0) never auto-triggers; On always forces the profile.
 *
 * The overlay is launch-only: saved prefs are never overwritten, so
 * Off (or Auto on a bigger phone) restores the player's exact saved
 * settings, mirroring Shadow's lowend-v1 pattern. OOM relief is
 * unproven until the reporter's large-area device test.
 */
final class LowRam {
    private LowRam() { }

    static final long GIB = 1L << 30;
    /** Auto ceiling: 4 GB class only, never unknown. */
    static final long AUTO_MAX_RAM = 5 * GIB;
    /** Overlay render mode (RenderRes, overlay-only, 768 px wide). */
    static final String RES_MODE = "432";
    static final int FPS_CAP = 30;
    /** DXVK caps written to dxvk.conf when effective (native).
     *  checker-ab-v1 (issue #24): the CI #76 value was 1024. The
     *  reporter's checkerboard tiles follow terrain/rock UVs (Lara,
     *  snow foreground and UI clean), which is the game's texture
     *  streaming placeholder shape, not AA/SGSR aliasing -- and on
     *  his 2460-wide panel lowram upscale is already off (>1920).
     *  1024 is below the game's 2 GB-class VRAM floor, so the
     *  streamer budget is the prime suspect. The A/B row below
     *  isolates it: default candidate 2048 (the same reported
     *  budget a non-lowram <=8 GB phone already gets), CI #76
     *  baseline 1024 one tap away, then filtering/texture/render
     *  single-variable profiles if 2048 alone does not clear it.
     *  Unproven until the reporter's same-scene screenshots. */
    static final int MAX_DEVICE_MEMORY_MB = 2048;
    static final String AB_VRAM2048 = "vram2048";
    static final String AB_VRAM1024 = "vram1024";
    static final String AB_FILT2X = "vram2048-filt2x";
    static final String AB_TEXMED = "vram2048-texmed";
    static final String AB_RENDER640 = "vram2048-640";
    static final String[] AB_PROFILES = {AB_VRAM2048, AB_VRAM1024,
            AB_FILT2X, AB_TEXMED, AB_RENDER640};
    static String normalizeAb(String ab) {
        for (String p : AB_PROFILES) if (p.equals(ab)) return ab;
        return AB_VRAM2048;
    }
    static int abMaxDeviceMemoryMb(String ab) {
        return AB_VRAM1024.equals(normalizeAb(ab)) ? 1024 : 2048;
    }
    /** Overlay render mode for the profile (432=768 wide, 360=640). */
    static String abResMode(String ab) {
        return AB_RENDER640.equals(normalizeAb(ab)) ? "360" : RES_MODE;
    }
    static final int COMPILER_THREADS = 2;
    static final int MAX_FRAME_LATENCY = 1;
    /** DXVK 1.9 allocator chunk (HP_DXVK_CHUNK_MB), default 32. */
    static final int CHUNK_MB = 16;
    /** Mesa on-disk shader cache cap (MESA_SHADER_CACHE_MAX_SIZE). */
    static final String MESA_CACHE_MAX = "128M";

    static String normalizeMode(String mode) {
        return "on".equals(mode) || "off".equals(mode) ? mode : "auto";
    }

    static final class State {
        final String mode, reason;
        final boolean effective;
        State(String mode, boolean effective, String reason) {
            this.mode = mode; this.effective = effective; this.reason = reason;
        }
    }

    static State decide(String mode, long ramBytes) {
        mode = normalizeMode(mode);
        if ("on".equals(mode)) return new State(mode, true, "manual-on");
        if ("off".equals(mode)) return new State(mode, false, "manual-off");
        if (ramBytes > 0 && ramBytes <= AUTO_MAX_RAM)
            return new State(mode, true, "ram<=5GiB");
        return new State(mode, false, ramBytes > 0 ? "auto-none" : "auto-unknown-ram");
    }
}
