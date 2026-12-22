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
    /** DXVK caps written to dxvk.conf when effective (native). */
    static final int MAX_DEVICE_MEMORY_MB = 1024;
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
