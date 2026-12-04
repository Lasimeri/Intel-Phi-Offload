package io.github.lasimeri.phioffload;

import io.github.lasimeri.phioffload.trace.Recorder;
import java.lang.reflect.Method;
import java.nio.file.Files;
import java.nio.file.Path;
import net.fabricmc.loader.api.entrypoint.PreLaunchEntrypoint;

/**
 * With -Dphioffload.audit=true: loads every class the mixins aim at (without initialising it),
 * counts the handlers that landed in it, runs the flight recorder for a moment and writes its
 * file, prints a verdict and ends the process before the game starts. Without the property it
 * does nothing. A gate for the build, not a part of play.
 */
public final class PhiAudit implements PreLaunchEntrypoint {
    private static final String[] TARGETS = {
        "net.minecraft.world.level.levelgen.synth.PerlinNoise", "net.minecraft.world.level.levelgen.synth.SmearedPerlinNoise",
        "net.minecraft.world.level.levelgen.synth.NoiseStack", "net.minecraft.world.level.levelgen.NoiseBasedChunkGenerator",
        "net.minecraft.server.level.ServerLevel", "net.minecraft.world.level.levelgen.densityfunction.DensitySampler$Bound",
        "net.minecraft.server.level.ChunkMap", "net.minecraft.server.level.DistanceManager", "net.minecraft.server.level.ChunkTaskPriorityQueue",
        "net.minecraft.world.level.chunk.ChunkGenerator", "net.minecraft.world.entity.Mob",
        "net.minecraft.world.entity.LivingEntity", "net.minecraft.world.level.levelgen.synth.SimplexNoise"};
    /**
     * Methods each target must carry; the last target is the control and must carry none. PerlinNoise: its
     * two injectors and the lambda that hands wrap to the offload, which is merged as a method of its own; the same
     * for SmearedPerlinNoise. NoiseBasedChunkGenerator: six timers, the terrain task queued, begun, ended, a column query begun, ended, and the redirect of doFill's finalDensity call (DensityFillServe). ChunkMap and
     * DistanceManager: one constant handler each. ChunkTaskPriorityQueue: three lane handlers. ChunkGenerator: the biome task begun, ended.
     * ServerLevel: four trace handlers plus one K_MC_GAMEPLAY tick handler. Mob & LivingEntity: one K_MC_GAMEPLAY handler each.
     */
    private static final int[] WANT = {3, 3, 2, 12, 5, 5, 1, 1, 3, 2, 1, 1, 0};

    @Override
    public void onPreLaunch() {
        if (!Boolean.getBoolean("phioffload.audit")) {
            return;
        }
        boolean pass = true;
        for (int i = 0; i < TARGETS.length; i++) {
            try {
                Class<?> target = Class.forName(TARGETS[i], false, PhiAudit.class.getClassLoader());
                int landed = 0;
                for (Method m : target.getDeclaredMethods()) {
                    landed += m.getName().contains("phioffload$") ? 1 : 0;
                }
                System.out.println("PHIOFFLOAD AUDIT " + TARGETS[i] + ": handlers " + landed + ", want " + WANT[i]);
                pass &= landed == WANT[i];
            } catch (Throwable t) {
                System.out.println("PHIOFFLOAD AUDIT " + TARGETS[i] + ": FAILED TO LOAD: " + t);
                pass = false;
            }
        }
        pass &= dp();
        pass &= recorder();
        pass &= reach();
        System.out.println("PHIOFFLOAD AUDIT " + (pass ? "PASS" : "FAIL"));
        System.exit(pass ? 0 : 3);
    }

    /** The chunk system at a view distance limit of 96 (PhiReachAudit); with the control property, the crash it must show. */
    private static boolean reach() {
        try {
            return PhiReachAudit.run(96, Boolean.getBoolean("phioffload.audit.noQueueClamp"));
        } catch (Throwable t) {
            System.out.println("PHIOFFLOAD AUDIT reach: FAILED: " + t);
            return false;
        }
    }

    /** The density library must load from the jar (or the property) and agree with the sizes Java was written for. */
    private static boolean dp() {
        try {
            String line = io.github.lasimeri.phioffload.dp.card.DensityCard.selfTest();
            System.out.println("PHIOFFLOAD AUDIT density library: " + (line == null ? "FAILED: " + io.github.lasimeri.phioffload.dp.card.DensityCard.why() : line));
            return line != null;
        } catch (Throwable t) {
            System.out.println("PHIOFFLOAD AUDIT density library: FAILED: " + t);
            return false;
        }
    }

    /** The recorder must start, see this thread spin for half a second, and write a file. */
    private static boolean recorder() {
        try {
            Recorder.start();
            long end = System.nanoTime() + 500_000_000L;
            double sink = 0;
            while (System.nanoTime() < end) {
                sink += Math.sqrt(sink + 1.0);
            }
            Path file = Path.of("phioffload-audit.jfr");
            String line = Recorder.dump(file);
            long bytes = Files.exists(file) ? Files.size(file) : -1;
            System.out.println("PHIOFFLOAD AUDIT recorder: " + Recorder.state() + "; " + line + "; bytes " + bytes + "; spun to " + (long) sink);
            return bytes > 0;
        } catch (Throwable t) {
            System.out.println("PHIOFFLOAD AUDIT recorder: FAILED: " + t);
            return false;
        }
    }
}
