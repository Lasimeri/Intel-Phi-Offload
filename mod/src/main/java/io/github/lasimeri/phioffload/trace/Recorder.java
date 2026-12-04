package io.github.lasimeri.phioffload.trace;

import java.io.IOException;
import java.nio.file.Path;
import java.time.Duration;
import jdk.jfr.Recording;

/**
 * The Java runtime's own flight recorder, started from inside the mod: stack samples of every
 * running Java thread, so the time inside terrain filling, surface building and the server tick
 * can be split without a hook on each hot method. Needs no launch flag; a runtime without the
 * recorder leaves the reason in state().
 */
public final class Recorder {
    private static Recording recording;
    private static String state = "flight recorder: not started";

    private Recorder() {}

    public static synchronized void start() {
        if (recording != null) {
            return;
        }
        boolean wantCpuTime = Boolean.getBoolean("phioffload.jfr.cputime");
        try {
            recording = open(wantCpuTime);
            state = wantCpuTime
                ? "flight recorder: sampling Java stacks every 10 ms, with CPU-time samples"
                : "flight recorder: sampling Java stacks every 10 ms (jdk.CPUTimeSample disabled for JDK 25 ZGC stability)";
        } catch (RuntimeException | LinkageError first) {
            try {
                recording = open(false);
                state = "flight recorder: sampling Java stacks every 10 ms (no CPU-time samples: " + first + ")";
            } catch (RuntimeException | LinkageError second) {
                state = "flight recorder: unavailable (" + second + ")";
            }
        }
    }

    private static Recording open(boolean cpuTime) {
        Recording r = new Recording();
        r.setName("phioffload");
        r.enable("jdk.ExecutionSample").withPeriod(Duration.ofMillis(10));
        r.enable("jdk.NativeMethodSample").withPeriod(Duration.ofMillis(20));
        if (cpuTime) {
            r.enable("jdk.CPUTimeSample").with("throttle", "10 ms");
        }
        r.setMaxAge(Duration.ofMinutes(45));
        r.start();
        return r;
    }

    /** Writes everything recorded so far to file; the recording goes on. */
    public static synchronized String dump(Path file) {
        if (recording == null) {
            return state;
        }
        try {
            recording.dump(file);
            return "flight recorder: written to " + file.getFileName();
        } catch (IOException | RuntimeException e) {
            return "flight recorder: dump failed (" + e + ")";
        }
    }

    public static synchronized String state() {
        return state;
    }
}
