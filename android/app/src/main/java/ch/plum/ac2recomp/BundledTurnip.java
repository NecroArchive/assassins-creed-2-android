package ch.plum.ac2recomp;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/** Adrenotools calls stat() on the driver, which cannot resolve APK member paths. */
final class BundledTurnip {
    static String prepare(String hooks, String cache) {
        int separator = hooks.indexOf("!/");
        if (separator < 0 || cache == null) return null;
        File dir = new File(cache, "bundled-turnip");
        File tmp = null;
        try (ZipFile apk = new ZipFile(hooks.substring(0, separator))) {
            ZipEntry entry = apk.getEntry("lib/arm64-v8a/libvulkan_turnip.so");
            if (entry == null || entry.getSize() <= 0) return null;
            Files.createDirectories(dir.toPath());
            File target = new File(dir, "libvulkan_turnip.so");
            tmp = File.createTempFile("turnip", ".tmp", dir);
            try (InputStream input = apk.getInputStream(entry)) {
                Files.copy(input, tmp.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
            if (tmp.length() != entry.getSize() || !tmp.setReadOnly()) return null;
            Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE);
            return dir.getAbsolutePath();
        } catch (IOException | SecurityException e) {
            return null;
        } finally {
            if (tmp != null) tmp.delete();
        }
    }
}
