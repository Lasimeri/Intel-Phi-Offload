package io.github.lasimeri.phioffload.card;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;

/**
 * Where libpvc.so (the card client) and libdp.so (the density program on the host: the worker's own check of a
 * request block, the arena of a program) are. An explicit place wins (-Dphioffload.lib and -Dphioffload.dplib, then
 * PHIOFFLOAD_LIB and PHIOFFLOAD_DPLIB); otherwise the copy inside the mod's jar is written to a temporary file once, so
 * a game started by a launcher needs no flag.
 */
public final class NativeLib {
    private static final String RESOURCE = "/natives/linux-x86_64/libpvc.so";
    private static final String DP_RESOURCE = "/natives/linux-x86_64/libdp.so";
    private static String extracted;
    private static String dpExtracted;

    private NativeLib() {}

    /** The library's path, or null with the reason in {@link #why()}. */
    public static synchronized String path() {
        String explicit = System.getProperty("phioffload.lib", System.getenv("PHIOFFLOAD_LIB"));
        if (explicit != null) {
            return explicit;
        }
        if (extracted == null) {
            extracted = extract(RESOURCE, "phioffload-libpvc-");
        }
        return extracted;
    }

    /** The density library's path, or null when neither a property nor the jar has it. */
    public static synchronized String dpPath() {
        String explicit = System.getProperty("phioffload.dplib", System.getenv("PHIOFFLOAD_DPLIB"));
        if (explicit != null) {
            return explicit;
        }
        if (dpExtracted == null) {
            dpExtracted = extract(DP_RESOURCE, "phioffload-libdp-");
        }
        return dpExtracted;
    }

    private static String extract(String resource, String prefix) {
        try (InputStream in = NativeLib.class.getResourceAsStream(resource)) {
            if (in == null) {
                return null;
            }
            Path out = Files.createTempFile(prefix, ".so");
            out.toFile().deleteOnExit();
            Files.copy(in, out, StandardCopyOption.REPLACE_EXISTING);
            return out.toString();
        } catch (IOException e) {
            return null;
        }
    }

    public static String why() {
        return "no card library: the jar has no " + RESOURCE + " and neither -Dphioffload.lib nor PHIOFFLOAD_LIB is set";
    }

    public static String dpWhy() {
        return "no density library: the jar has no " + DP_RESOURCE + " and neither -Dphioffload.dplib nor PHIOFFLOAD_DPLIB is set";
    }
}
