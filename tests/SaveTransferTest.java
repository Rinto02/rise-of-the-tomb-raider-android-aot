package com.rottr.android;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/** Host test for save-transfer-v1 (issue #19). Run with:
 *  javac -d /tmp/st android/app/src/main/java/com/rottr/android/SaveTransfer.java \
 *        tests/SaveTransferTest.java && java -cp /tmp/st com.rottr.android.SaveTransferTest */
public class SaveTransferTest {
    private static void check(boolean c, String m) {
        if (!c) throw new AssertionError(m);
        System.out.println("ok " + m);
    }

    public static void main(String[] args) throws Exception {
        check(SaveTransfer.normalizeEntry("76561197960267366/profile.dat") != null, "steamid profile");
        check(SaveTransfer.normalizeEntry("save1.dat") != null, "root save");
        check(SaveTransfer.normalizeEntry(
                "Documents/Rise of the Tomb Raider/76561197960267366/save2.dat") != null, "pc layout");
        check(SaveTransfer.normalizeEntry(
                "rottr-saves-20261221-120000/76561197960267366/lastauto.dat") != null, "download export layout");
        check(SaveTransfer.normalizeEntry(
                "userdata/12345678/391220/remote/save3.dat") != null, "steam remote layout");
        check(SaveTransfer.normalizeEntry("../evil.dat") == null, "traversal");
        check(SaveTransfer.normalizeEntry("76561197960267366/../../evil.dat") == null,
                "nested traversal");
        check(SaveTransfer.normalizeEntry("/abs/save1.dat") == null, "absolute");
        check(SaveTransfer.normalizeEntry("C:/save1.dat") == null, "drive");
        check(SaveTransfer.normalizeEntry("evil.exe") == null, "exe rejected");
        check(SaveTransfer.normalizeEntry("config.ini") == null, "ini rejected");
        check(SaveTransfer.normalizeEntry("random/save1.dat") == null, "non-steamid dir rejected");

        Path tmp = Files.createTempDirectory("rottr-save-test");
        File saves = new File(tmp.toFile(), "saves");
        File id = new File(saves, "76561197960267366");
        id.mkdirs();
        Files.write(new File(id, "profile.dat").toPath(), "PROFILE".getBytes(StandardCharsets.UTF_8));
        Files.write(new File(id, "save1.dat").toPath(), "SAVE1".getBytes(StandardCharsets.UTF_8));
        Files.write(new File(saves, "notes.txt").toPath(), "nope".getBytes(StandardCharsets.UTF_8));

        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        SaveTransfer.Result r = SaveTransfer.exportSaves(saves, bos);
        check(r.files == 2, "export counts 2, got " + r.files);

        Files.delete(new File(id, "save1.dat").toPath());
        Files.write(new File(id, "profile.dat").toPath(), "NEWER".getBytes(StandardCharsets.UTF_8));
        SaveTransfer.Result r2 = SaveTransfer.importSaves(saves,
                new File(tmp.toFile(), "staging"), tmp.toFile(),
                new ByteArrayInputStream(bos.toByteArray()));
        check(r2.files == 2, "import counts 2");
        check("SAVE1".equals(new String(
                Files.readAllBytes(new File(id, "save1.dat").toPath()), StandardCharsets.UTF_8)),
                "save restored");
        check(r2.backupDir != null
                && new File(r2.backupDir, "76561197960267366/profile.dat").exists(),
                "backup made");
        check("NEWER".equals(new String(Files.readAllBytes(
                new File(r2.backupDir, "76561197960267366/profile.dat").toPath()),
                StandardCharsets.UTF_8)), "backup has pre-import profile");

        ByteArrayOutputStream evil = new ByteArrayOutputStream();
        try (ZipOutputStream z = new ZipOutputStream(evil)) {
            z.putNextEntry(new ZipEntry("../evil.dat"));
            z.write(1);
            z.closeEntry();
        }
        boolean rejected = false;
        try {
            SaveTransfer.importSaves(saves, new File(tmp.toFile(), "staging2"), tmp.toFile(),
                    new ByteArrayInputStream(evil.toByteArray()));
        } catch (IOException e) {
            rejected = true;
        }
        check(rejected, "evil zip rejected");
        check(!new File(tmp.toFile(), "evil.dat").exists(), "no traversal write");
        System.out.println("ALL PASS");
    }
}
