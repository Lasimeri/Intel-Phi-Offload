package io.github.lasimeri.phioffload.card;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;

/**
 * Where libpvc.so is. An explicit place wins (-Dphioffload.lib, then PHIOFFLOAD_LIB); otherwise the
 * copy inside the mod's jar is written to a temporary file once, so a game started by a launcher
 * needs no flag.
 */
public final class NativeLib {
    private static final String RESOURCE = "/natives/linux-x86_64/libpvc.so";
    private static String extracted;

    private NativeLib() {}

    /** The library's path, or null with the reason in {@link #why()}. */
    public static synchronized String path() {
        String explicit = System.getProperty("phioffload.lib", System.getenv("PHIOFFLOAD_LIB"));
        if (explicit != null) {
            return explicit;
        }
        if (extracted == null) {
            try (InputStream in = NativeLib.class.getResourceAsStream(RESOURCE)) {
                if (in == null) {
                    return null;
                }
                Path out = Files.createTempFile("phioffload-libpvc-", ".so");
                out.toFile().deleteOnExit();
                Files.copy(in, out, StandardCopyOption.REPLACE_EXISTING);
                extracted = out.toString();
            } catch (IOException e) {
                return null;
            }
        }
        return extracted;
    }

    public static String why() {
        return "no card library: the jar has no " + RESOURCE + " and neither -Dphioffload.lib nor PHIOFFLOAD_LIB is set";
    }
}
