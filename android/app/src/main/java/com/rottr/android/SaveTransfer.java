package com.rottr.android;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/**
 * save-transfer-v1: launcher-only save export/import (issue #19).
 *
 * Saves live in app-private storage (Launcher.saveDir(), W64_SAVEDIR),
 * so uninstalling deletes them and users cannot back them up. Export
 * zips that tree to a user-chosen SAF document; import restores a zip
 * after validating every entry. Saves stay private by default: nothing
 * leaves the app except through the explicit Export action.
 *
 * Accepted layout (what the game actually writes, plus the PC
 * Documents layout so a desktop backup can be imported directly):
 *   profile.dat, saveN.dat            (save-dir root, RemoteStorage)
 *   <SteamID64>/profile.dat, saveN.dat (Documents routing)
 *   Rise of the Tomb Raider/<SteamID64>/... (PC Documents / emulator zip)
 *   rottr-saves-<ts>/...               (zip of the Download export folder)
 *   userdata/<id>/391220/remote/...    (Steam RemoteStorage layout)
 *   saves/...                          (zip of the save dir itself)
 * Only .dat profile/save files are accepted; anything else, absolute
 * paths, ".." traversal, drive letters and oversized entries are
 * rejected before a single byte is written into the save dir.
 */
final class SaveTransfer {
    static final String MARKER = "save-transfer-v1";
    static final String MANIFEST = "rottr-save-export.txt";
    private static final int MAX_ENTRIES = 256;
    private static final int MAX_DEPTH = 4;
    private static final long MAX_FILE_BYTES = 256L * 1024 * 1024;
    private static final long MAX_TOTAL_BYTES = 512L * 1024 * 1024;

    private SaveTransfer() { }

    static final class Result {
        final int files;
        final long bytes;
        final File backupDir; // import only; null when nothing existed

        Result(int files, long bytes, File backupDir) {
            this.files = files;
            this.bytes = bytes;
            this.backupDir = backupDir;
        }
    }

    /** Normalize a zip entry name to a save-dir-relative path, or null
     *  when the entry is not an expected profile/save file. Pure and
     *  host-testable; this is the traversal/allowlist gate. */
    static String normalizeEntry(String name) {
        if (name == null) return null;
        String n = name.replace('\\', '/').trim();
        if (n.isEmpty() || n.endsWith("/")) return null; // directory entry
        if (n.startsWith("/") || n.startsWith("../") || n.contains("/../")
                || n.endsWith("/..") || n.equals("..")) return null;
        if (n.length() >= 2 && n.charAt(1) == ':') return null; // C:/...
        // Strip known container prefixes (PC Documents / save-dir zip).
        String low = n.toLowerCase(Locale.US);
        int doc = low.indexOf("rise of the tomb raider/");
        if (doc >= 0) {
            // PC Documents / emulator zip, possibly nested under
            // Documents/ or a user folder: keep what follows the title.
            n = n.substring(doc + "rise of the tomb raider/".length());
        } else if (low.startsWith("saves/")) {
            n = n.substring("saves/".length());
        } else if (low.startsWith("rottr-saves-") && n.contains("/")) {
            n = n.substring(n.indexOf('/') + 1);
        } else {
            // Steam userdata/<id>/391220/remote/<save files>
            String[] seg = low.split("/");
            for (int i = 0; i + 1 < seg.length; i++) {
                if (seg[i].equals("391220") && seg[i + 1].equals("remote")) {
                    n = n.substring(n.toLowerCase(Locale.US).indexOf("remote/") + 7);
                    break;
                }
            }
        }
        if (MANIFEST.equalsIgnoreCase(n)) return MANIFEST;
        String[] parts = n.split("/");
        if (parts.length == 0 || parts.length > MAX_DEPTH) return null;
        for (String p : parts) {
            if (p.isEmpty() || p.equals(".") || p.equals("..")) return null;
        }
        String base = parts[parts.length - 1].toLowerCase(Locale.US);
        if (!base.endsWith(".dat")) return null;
        // profile.dat / saveN.dat / autosave*.dat / checkpoint*.dat and
        // any other .dat the RemoteStorage layer may name; no executables,
        // configs or archives ever pass.
        if (parts.length > 1) {
            // Parent dirs must be a SteamID64 folder (or nested under one).
            String parent = parts[0];
            for (int i = 0; i < parent.length(); i++) {
                if (!Character.isDigit(parent.charAt(i))) return null;
            }
            if (parent.length() < 5) return null;
        }
        return n;
    }

    /** Zip every save file under saveDir into out. Returns counts;
     *  files == 0 means there was nothing to export. */
    static Result exportSaves(File saveDir, OutputStream out) throws IOException {
        List<File> files = new ArrayList<>();
        collect(saveDir, saveDir, 0, files);
        long total = 0;
        try (ZipOutputStream zip = new ZipOutputStream(out)) {
            String manifest = MARKER + "\nRise of the Tomb Raider Android save export\n"
                    + "files=" + files.size() + "\n";
            zip.putNextEntry(new ZipEntry(MANIFEST));
            zip.write(manifest.getBytes(StandardCharsets.UTF_8));
            zip.closeEntry();
            byte[] buf = new byte[64 * 1024];
            for (File f : files) {
                String rel = saveDir.toPath().relativize(f.toPath()).toString()
                        .replace(File.separatorChar, '/');
                ZipEntry e = new ZipEntry(rel);
                e.setTime(f.lastModified());
                zip.putNextEntry(e);
                try (InputStream in = new FileInputStream(f)) {
                    int r;
                    while ((r = in.read(buf)) > 0) {
                        zip.write(buf, 0, r);
                        total += r;
                    }
                }
                zip.closeEntry();
            }
        }
        return new Result(files.size(), total, null);
    }

    private static void collect(File root, File dir, int depth, List<File> out) {
        if (depth > MAX_DEPTH) return;
        File[] kids = dir.listFiles();
        if (kids == null) return;
        for (File k : kids) {
            if (k.isDirectory()) {
                collect(root, k, depth + 1, out);
            } else if (k.isFile() && k.length() > 0
                    && !k.getName().endsWith(".migrating")
                    && normalizeEntry(root.toPath().relativize(k.toPath()).toString()
                            .replace(File.separatorChar, '/')) != null) {
                out.add(k);
            }
        }
    }

    /**
     * Restore saves from a zip stream. Every entry is validated and
     * staged under stagingDir first; only then are existing saves
     * backed up (backupRoot/saves-backup-<ts>) and staged files moved
     * into saveDir, overwriting same-name files and keeping others.
     * A rejected zip changes nothing.
     */
    static Result importSaves(File saveDir, File stagingDir, File backupRoot,
                              InputStream in) throws IOException {
        deleteTree(stagingDir);
        if (!stagingDir.mkdirs() && !stagingDir.isDirectory()) {
            throw new IOException("cannot create staging dir");
        }
        int files = 0;
        long total = 0;
        List<File> staged = new ArrayList<>();
        try (ZipInputStream zip = new ZipInputStream(in)) {
            ZipEntry e;
            int entries = 0;
            byte[] buf = new byte[64 * 1024];
            while ((e = zip.getNextEntry()) != null) {
                if (++entries > MAX_ENTRIES) throw new IOException("too many files in zip");
                if (e.isDirectory()) continue;
                String rel = normalizeEntry(e.getName());
                if (rel == null) {
                    throw new IOException("not a save file: " + e.getName());
                }
                if (MANIFEST.equals(rel)) continue;
                File dst = new File(stagingDir, rel);
                File parent = dst.getParentFile();
                if (parent != null) parent.mkdirs();
                long size = 0;
                try (OutputStream os = new FileOutputStream(dst)) {
                    int r;
                    while ((r = zip.read(buf)) > 0) {
                        size += r;
                        total += r;
                        if (size > MAX_FILE_BYTES || total > MAX_TOTAL_BYTES) {
                            throw new IOException("save file too large: " + e.getName());
                        }
                        os.write(buf, 0, r);
                    }
                }
                if (size == 0) { dst.delete(); continue; }
                if (e.getTime() > 0) dst.setLastModified(e.getTime());
                staged.add(dst);
                files++;
            }
        }
        if (files == 0) {
            deleteTree(stagingDir);
            throw new IOException("no profile/save .dat files in zip");
        }
        // Back up what is there now before overwriting anything.
        File backup = null;
        List<File> existing = new ArrayList<>();
        collect(saveDir, saveDir, 0, existing);
        if (!existing.isEmpty()) {
            String ts = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US)
                    .format(new java.util.Date());
            backup = new File(backupRoot, "saves-backup-" + ts);
            for (File f : existing) {
                File dst = new File(backup, saveDir.toPath().relativize(f.toPath()).toString());
                File parent = dst.getParentFile();
                if (parent != null) parent.mkdirs();
                Files.copy(f.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING);
                dst.setLastModified(f.lastModified());
            }
        }
        saveDir.mkdirs();
        for (File f : staged) {
            String rel = stagingDir.toPath().relativize(f.toPath()).toString();
            File dst = new File(saveDir, rel);
            File parent = dst.getParentFile();
            if (parent != null) parent.mkdirs();
            Files.copy(f.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING);
            dst.setLastModified(f.lastModified());
        }
        deleteTree(stagingDir);
        return new Result(files, total, backup);
    }

    private static void deleteTree(File f) {
        if (f == null || !f.exists()) return;
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) deleteTree(k);
        f.delete();
    }
}
