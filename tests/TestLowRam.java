package com.rottr.android;

// lowram-v1 (issue #22) decision tests: Auto triggers on 4 GB-class
// RAM only, never on unknown RAM or a 6 GB phone; On/Off always win.
//   javac -d /tmp/lrt android/app/src/main/java/com/rottr/android/LowRam.java tests/TestLowRam.java
//   java -cp /tmp/lrt com.rottr.android.TestLowRam
public class TestLowRam {
    static int fails = 0;
    static void check(boolean c, String what) {
        if (!c) { System.out.println("FAIL " + what); fails++; }
    }
    static void decide(String mode, long ram, boolean eff, String reason) {
        LowRam.State s = LowRam.decide(mode, ram);
        check(s.effective == eff && reason.equals(s.reason),
                mode + " ram=" + ram + " -> effective=" + s.effective
                        + " reason=" + s.reason + ", want " + eff + "/" + reason);
    }
    public static void main(String[] args) {
        long gib = LowRam.GIB;
        // Reporter class: 4 GB phone reports ~3.6 GiB totalMem.
        decide("auto", 36 * gib / 10, true, "ram<=5GiB");
        decide("auto", 4 * gib, true, "ram<=5GiB");
        decide("auto", 5 * gib, true, "ram<=5GiB");
        // 6 GB phone (~5.5 GiB) and bigger: no auto trigger.
        decide("auto", 55 * gib / 10, false, "auto-none");
        decide("auto", 12 * gib, false, "auto-none");
        // Unknown RAM never auto-triggers.
        decide("auto", 0, false, "auto-unknown-ram");
        decide("auto", -1, false, "auto-unknown-ram");
        // Manual modes win at any RAM, including unknown.
        decide("on", 12 * gib, true, "manual-on");
        decide("on", 0, true, "manual-on");
        decide("off", 36 * gib / 10, false, "manual-off");
        // Junk/absent mode normalizes to auto.
        decide(null, 36 * gib / 10, true, "ram<=5GiB");
        decide("junk", 12 * gib, false, "auto-none");
        check("auto".equals(LowRam.normalizeMode(null)), "null -> auto");
        check("on".equals(LowRam.normalizeMode("on")), "on kept");
        // Overlay constants stay the documented experimental caps.
        check("432".equals(LowRam.RES_MODE), "res mode 432");
        check(LowRam.FPS_CAP == 30, "fps cap 30");
        // checker-ab-v1 (issue #24): candidate default 2048, the
        // CI #76 baseline 1024 stays one profile away.
        check(LowRam.MAX_DEVICE_MEMORY_MB == 2048, "maxDeviceMemory 2048");
        check(LowRam.abMaxDeviceMemoryMb(LowRam.AB_VRAM2048) == 2048, "ab 2048");
        check(LowRam.abMaxDeviceMemoryMb(LowRam.AB_VRAM1024) == 1024, "ab 1024 baseline");
        check(LowRam.abMaxDeviceMemoryMb(LowRam.AB_FILT2X) == 2048, "ab filt2x 2048");
        check(LowRam.abMaxDeviceMemoryMb(LowRam.AB_TEXMED) == 2048, "ab texmed 2048");
        check(LowRam.abMaxDeviceMemoryMb(LowRam.AB_RENDER640) == 2048, "ab 640 2048");
        check(LowRam.AB_VRAM2048.equals(LowRam.normalizeAb(null)), "ab null -> candidate");
        check(LowRam.AB_VRAM2048.equals(LowRam.normalizeAb("junk")), "ab junk -> candidate");
        check("432".equals(LowRam.abResMode(LowRam.AB_VRAM2048)), "ab res 768 wide");
        check("360".equals(LowRam.abResMode(LowRam.AB_RENDER640)), "ab res 640 wide");
        // lowram-render-v2 (issue #24): 576/512-wide profiles.
        check(LowRam.abMaxDeviceMemoryMb(LowRam.AB_RENDER576) == 2048, "ab 576 2048");
        check(LowRam.abMaxDeviceMemoryMb(LowRam.AB_RENDER512) == 2048, "ab 512 2048");
        check("320".equals(LowRam.abResMode(LowRam.AB_RENDER576)), "ab res 576 wide");
        check("288".equals(LowRam.abResMode(LowRam.AB_RENDER512)), "ab res 512 wide");
        check(LowRam.abRenderWidth(LowRam.AB_VRAM1024) == 768, "ab width baseline 768");
        check(LowRam.abDescription(LowRam.AB_VRAM1024).contains("1024 only"), "ab desc 1024");
        check(LowRam.abDescription(LowRam.AB_RENDER512).contains("512-wide"), "ab desc 512");
        check(LowRam.COMPILER_THREADS == 2, "compiler threads 2");
        check(LowRam.MAX_FRAME_LATENCY == 1, "maxFrameLatency 1");
        check(LowRam.CHUNK_MB == 16, "chunk 16 MiB");
        if (fails > 0) { System.out.println(fails + " FAILURES"); System.exit(1); }
        System.out.println("LowRam OK");
    }
}
