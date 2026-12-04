package io.github.lasimeri.phioffload;

import io.github.lasimeri.phioffload.card.CardLink;
import io.github.lasimeri.phioffload.card.NativeLib;
import io.github.lasimeri.phioffload.card.PolyGate;
import io.github.lasimeri.phioffload.card.Pvc;
import io.github.lasimeri.phioffload.dp.card.DensityCard;
import io.github.lasimeri.phioffload.dp.card.DpRunner;
import io.github.lasimeri.phioffload.gameplay.PhiGameplayOffload;
import io.github.lasimeri.phioffload.gfx.MvexRenderer;
import io.github.lasimeri.phioffload.gfx.PhiFrameGen;
import io.github.lasimeri.phioffload.limits.Limits;
import io.github.lasimeri.phioffload.offload.Offload;
import io.github.lasimeri.phioffload.trace.Recorder;
import io.github.lasimeri.phioffload.trace.Trace;
import java.io.IOException;
import java.io.Reader;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.LocalDateTime;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.Properties;
import net.fabricmc.api.ModInitializer;
import net.fabricmc.fabric.api.command.v2.CommandRegistrationCallback;
import net.fabricmc.fabric.api.event.lifecycle.v1.ServerLifecycleEvents;
import net.fabricmc.loader.api.FabricLoader;
import net.minecraft.commands.Commands;
import net.minecraft.network.chat.Component;
import net.minecraft.server.MinecraftServer;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * The mod's entry. Offloads the Perlin noise volume fills of world generation to the card (see
 * Offload) in the mode config/phioffload.properties names (offload=check, on or off; check when the
 * file is new; fallback=host or off decides whether the game's own noise code may still run), and measures: counters (Trace) and the offload's own numbers go to
 * phioffload-profile.txt in the game folder every 30 s of wall clock and when a world closes;
 * stack samples (Recorder) go to phioffload-trace.jfr when a world closes. Once at server start it
 * checks that the card answers. Commands: /phi profile (anyone), /phi poly (operators).
 */
public final class PhiOffload implements ModInitializer {
    public static final String MOD_ID = "phioffload";
    private static final Logger LOG = LoggerFactory.getLogger(MOD_ID);
    private static final String WINDOW = "/dev/shm/phi-hostmem";
    private static final String PROFILE_FILE = "phioffload-profile.txt";
    private static final String RECORDING_FILE = "phioffload-trace.jfr";
    private static final String CONFIG_FILE = "phioffload.properties";
    private static final long WRITE_EVERY_MS = 30_000;
    private static final int CHAT_LINES = 16;
    private static volatile MinecraftServer running;

    @Override
    public void onInitialize() {
        Recorder.start();
        configure();
        CommandRegistrationCallback.EVENT.register((dispatcher, registryAccess, environment) -> dispatcher.register(
            Commands.literal("phi")
                .then(Commands.literal("poly").requires(Commands.hasPermission(Commands.LEVEL_GAMEMASTERS))
                    .executes(context -> {
                        PolyGate.Result result = poly();
                        context.getSource().sendSuccess(() -> Component.literal("phi poly: " + result.line()), false);
                        return result.pass() ? 1 : 0;
                    }))
                .then(Commands.literal("profile").executes(context -> {
                    List<String> lines = dump();
                    for (int i = 0; i < lines.size() && i < CHAT_LINES; i++) {
                        String line = lines.get(i);
                        context.getSource().sendSuccess(() -> Component.literal(line), false);
                    }
                    return 1;
                }))
                .then(Commands.literal("gfx")
                    .then(Commands.literal("on").executes(context -> {
                        MvexRenderer.setEnabled(true);
                        context.getSource().sendSuccess(() -> Component.literal("phi gfx: ON (6-Stage Pure 512-Bit MVEX Engine, preset=" + MvexRenderer.getPresetName() + ", scale=" + MvexRenderer.getScaleDiv() + "x)"), false);
                        return 1;
                    }))
                    .then(Commands.literal("off").executes(context -> {
                        MvexRenderer.setEnabled(false);
                        context.getSource().sendSuccess(() -> Component.literal("phi gfx: OFF"), false);
                        return 1;
                    }))
                    .then(Commands.literal("native").executes(context -> {
                        MvexRenderer.setScaleDiv(1);
                        context.getSource().sendSuccess(() -> Component.literal("phi gfx: native 1x resolution (strictly 16-aligned)"), false);
                        return 1;
                    }))
                    .then(Commands.literal("half").executes(context -> {
                        MvexRenderer.setScaleDiv(2);
                        context.getSource().sendSuccess(() -> Component.literal("phi gfx: 2x pure-VEX CAS upscale mode (960x544->1920x1080)"), false);
                        return 1;
                    }))
                    .then(Commands.literal("preset")
                        .then(Commands.literal("fast").executes(context -> {
                            MvexRenderer.setPreset("fast");
                            context.getSource().sendSuccess(() -> Component.literal("phi gfx preset: FAST (textures + lightmaps + AO + fog)"), false);
                            return 1;
                        }))
                        .then(Commands.literal("balanced").executes(context -> {
                            MvexRenderer.setPreset("balanced");
                            context.getSource().sendSuccess(() -> Component.literal("phi gfx preset: BALANCED (+shadows +PBR +water reflections +clouds +weather)"), false);
                            return 1;
                        }))
                        .then(Commands.literal("ultra").executes(context -> {
                            MvexRenderer.setPreset("ultra");
                            context.getSource().sendSuccess(() -> Component.literal("phi gfx preset: ULTRA (+soft Bayer penumbra +volumetric godrays +aurora)"), false);
                            return 1;
                        }))
                        .then(Commands.literal("lux").executes(context -> {
                            MvexRenderer.setPreset("lux");
                            context.getSource().sendSuccess(() -> Component.literal("phi gfx preset: LUX v1.2 (complete ground-truth Lux shader port in 512-bit MVEX + Prism2024 VEX post)"), false);
                            return 1;
                        })))
                    .then(Commands.literal("distance")
                        .then(Commands.literal("8").executes(context -> { MvexRenderer.setDistanceChunks(8); context.getSource().sendSuccess(() -> Component.literal("phi gfx distance: 8 chunks (128m)"), false); return 1; }))
                        .then(Commands.literal("12").executes(context -> { MvexRenderer.setDistanceChunks(12); context.getSource().sendSuccess(() -> Component.literal("phi gfx distance: 12 chunks (192m)"), false); return 1; }))
                        .then(Commands.literal("15").executes(context -> { MvexRenderer.setDistanceChunks(15); context.getSource().sendSuccess(() -> Component.literal("phi gfx distance: 15 chunks (240m)"), false); return 1; })))
                    .then(Commands.literal("bloom")
                        .then(Commands.literal("on").executes(context -> { MvexRenderer.setBloomEnabled(true); context.getSource().sendSuccess(() -> Component.literal("phi gfx bloom: ON (8-core pure-VEX FP16 bloom)"), false); return 1; }))
                        .then(Commands.literal("off").executes(context -> { MvexRenderer.setBloomEnabled(false); context.getSource().sendSuccess(() -> Component.literal("phi gfx bloom: OFF"), false); return 1; })))
                    .then(Commands.literal("reload").executes(context -> {
                        MvexRenderer.triggerAtlasReload();
                        context.getSource().sendSuccess(() -> Component.literal("phi gfx: Partition 1 Morton atlas & world ring queued for full rebuild"), false);
                        return 1;
                    }))
                    .then(Commands.literal("stats").executes(context -> {
                        context.getSource().sendSuccess(() -> Component.literal(MvexRenderer.statsLine()), false);
                        return 1;
                    })))
                .then(Commands.literal("fg")
                    .then(Commands.literal("on").executes(context -> {
                        PhiFrameGen.setEnabled(true);
                        context.getSource().sendSuccess(() -> Component.literal("phi fg: ON (Adaptive 2x MVEX Optical-Flow on Card 0 Partition 1)"), false);
                        return 1;
                    }))
                    .then(Commands.literal("off").executes(context -> {
                        PhiFrameGen.setEnabled(false);
                        context.getSource().sendSuccess(() -> Component.literal("phi fg: OFF (native 1x GPU/Iris passthrough)"), false);
                        return 1;
                    }))
                    .then(Commands.literal("smooth")
                        .then(Commands.literal("on").executes(context -> {
                            PhiFrameGen.setSmoothEnabled(true);
                            context.getSource().sendSuccess(() -> Component.literal("phi fg smooth: ON (AMD 3x3 weighted MVEX vector smoothing)"), false);
                            return 1;
                        }))
                        .then(Commands.literal("off").executes(context -> {
                            PhiFrameGen.setSmoothEnabled(false);
                            context.getSource().sendSuccess(() -> Component.literal("phi fg smooth: OFF"), false);
                            return 1;
                        })))
                    .then(Commands.literal("quality")
                        .then(Commands.literal("fast").executes(context -> {
                            PhiFrameGen.setHighQuality(false);
                            context.getSource().sendSuccess(() -> Component.literal("phi fg quality: FAST (2x luma field, ~7.2 ms Card 0, 47.7 dB PSNR)"), false);
                            return 1;
                        }))
                        .then(Commands.literal("high").executes(context -> {
                            PhiFrameGen.setHighQuality(true);
                            context.getSource().sendSuccess(() -> Component.literal("phi fg quality: HIGH (1x full-res luma field, ~10.2 ms Card 0)"), false);
                            return 1;
                        })))
                    .then(Commands.literal("mode")
                        .then(Commands.literal("adaptive").executes(context -> {
                            PhiFrameGen.setAdaptiveMode(true);
                            context.getSource().sendSuccess(() -> Component.literal("phi fg mode: ADAPTIVE (auto-skips on scene cuts, static frames, and >285 FPS)"), false);
                            return 1;
                        }))
                        .then(Commands.literal("always").executes(context -> {
                            PhiFrameGen.setAdaptiveMode(false);
                            context.getSource().sendSuccess(() -> Component.literal("phi fg mode: ALWAYS (2x generation active at all native FPS, still guards scene cuts & static)"), false);
                            return 1;
                        })))
                    .then(Commands.literal("stats").executes(context -> {
                        context.getSource().sendSuccess(() -> Component.literal(PhiFrameGen.statsLine()), false);
                        return 1;
                    })))
                .then(Commands.literal("gameplay")
                    .then(Commands.literal("on").executes(context -> {
                        PhiGameplayOffload.setEnabled(true);
                        context.getSource().sendSuccess(() -> Component.literal("phi gameplay: ON (live K_MC_GAMEPLAY=52 mob/entity/fluid tick offload on Card 0)"), false);
                        return 1;
                    }))
                    .then(Commands.literal("off").executes(context -> {
                        PhiGameplayOffload.setEnabled(false);
                        context.getSource().sendSuccess(() -> Component.literal("phi gameplay: OFF"), false);
                        return 1;
                    }))
                    .then(Commands.literal("stats").executes(context -> {
                        context.getSource().sendSuccess(() -> Component.literal(PhiGameplayOffload.statsLine()), false);
                        return 1;
                    })))));
        ServerLifecycleEvents.SERVER_STARTING.register(server -> CardLink.stopping(false));
        ServerLifecycleEvents.SERVER_STARTED.register(server -> {
            running = server;
            Thread check = new Thread(() -> {
                String line = polyAndInitWorldstore();
                Trace.card("card check at server start: " + line);
                LOG.info("phioffload startup card check: {}", line);
            }, "phioffload-card-check");
            check.setDaemon(true);
            check.start();
        });
        ServerLifecycleEvents.SERVER_STOPPING.register(server -> {
            CardLink.stopping(true); // from here on nothing waits for a silent card: the world must be saved
            LOG.info("phioffload: {}", Recorder.dump(FabricLoader.getInstance().getGameDir().resolve(RECORDING_FILE)));
            dump();
            running = null;
        });
        Thread writer = new Thread(PhiOffload::writeForever, "phioffload-profile-writer");
        writer.setDaemon(true);
        writer.start();
        LOG.info("phioffload 0.12.0 (Full-Card 240-Thread KNC: 60 cores, 12 GiB GDDR5 WorldStore, gameplay={} [K_MC_GAMEPLAY=52], fg={}, gfx={}): offload mode {}, {}; view distance limit {}; {}; density volumes from the card: {}; the profile goes to {} in the game folder",
            PhiGameplayOffload.isEnabled() ? "ON" : "off",
            PhiFrameGen.isEnabled() ? "ON" : "off",
            MvexRenderer.isEnabled() ? "ON" : "off",
            Offload.mode().name().toLowerCase(Locale.ROOT),
            Offload.hostFallback() ? "fallback to the host's code allowed" : "the host waits for the card, no fallback to its own code",
            Limits.maxViewDistance(), Recorder.state(), DensityCard.selfTest() == null ? "no (" + DensityCard.why() + ")" : "yes", PROFILE_FILE);
    }

    /**
     * config/phioffload.properties, written with its defaults when missing: offload = check | on | off, and
     * maxViewDistance, the view distance the server accepts (32 is the game's own limit).
     */
    private static void configure() {
        Path file = FabricLoader.getInstance().getConfigDir().resolve(CONFIG_FILE);
        try {
            if (Files.notExists(file)) {
                Files.write(file, List.of(
                    "# Phi Offload. offload = check | on | off",
                    "#   check: the card computes, the game's own result goes into the world, every card float is compared with it",
                    "#   on:    the card's floats go into the world",
                    "#   off:   nothing is sent to the card",
                    "offload=check",
                    "# fallback = host | off, for offload=on: what happens to a noise fill the card was not asked for ahead of time",
                    "#   host: the game's own code computes it on the host",
                    "#   off:  it is sent to the card and the host WAITS for the card, as long as the card takes; no noise",
                    "#         fill runs on the host; a card that is late or unreachable makes generation stand still until it answers",
                    "fallback=host",
                    "# maxViewDistance: the view distance the server accepts, 32 (the game's limit) to 124",
                    "maxViewDistance=32",
                    "# gameplay = on | off: live 20-TPS K_MC_GAMEPLAY=52 mob/entity/fluid tick offload on Card 0 (toggle via /phi gameplay on|off)",
                    "gameplay=on",
                    "# gfx = off | on: optional Card 0 Partition 1 MVEX renderer (default off; toggle in-game with /phi gfx on|off)",
                    "gfx=off",
                    "# fg = off | on: optional Adaptive 2x MVEX Optical-Flow Frame Generation on Card 0 Partition 1 (default off; toggle via /phi fg on|off)",
                    "fg=off"));
            }
            Properties p = new Properties();
            try (Reader in = Files.newBufferedReader(file)) {
                p.load(in);
            }
            Limits.setMaxViewDistance(Integer.parseInt(p.getProperty("maxViewDistance", "32").trim()));
            String fallback = p.getProperty("fallback", "host").trim().toLowerCase(Locale.ROOT);
            if (!fallback.equals("host") && !fallback.equals("off")) {
                throw new IllegalArgumentException("fallback=" + fallback);
            }
            Offload.configure(Offload.Mode.valueOf(p.getProperty("offload", "check").trim().toUpperCase(Locale.ROOT)), fallback.equals("host"));
            PhiGameplayOffload.setEnabled(!"off".equalsIgnoreCase(p.getProperty("gameplay", "on").trim()));
            MvexRenderer.setEnabled("on".equalsIgnoreCase(p.getProperty("gfx", "off").trim()));
            PhiFrameGen.setEnabled("on".equalsIgnoreCase(p.getProperty("fg", "off").trim()));
        } catch (IOException | IllegalArgumentException e) {
            LOG.warn("phioffload: {} is unreadable or holds a value it does not know; the offload stays off, the view distance limit 32", file, e);
            Offload.configure(Offload.Mode.OFF, true);
            Limits.setMaxViewDistance(Limits.VANILLA);
        }
    }

    private static void writeForever() {
        while (true) {
            try {
                Thread.sleep(WRITE_EVERY_MS);
            } catch (InterruptedException e) {
                return;
            }
            dump();
        }
    }

    /** Writes the trace to the profile file and returns its lines. */
    private static synchronized List<String> dump() {
        List<String> lines = new ArrayList<>();
        lines.add("written " + LocalDateTime.now());
        lines.add(Recorder.state());
        lines.add("view distance limit " + Limits.maxViewDistance() + " (the game's own is 32)");
        lines.add(distances());
        lines.addAll(PhiGameplayOffload.report());
        lines.addAll(Offload.report());
        lines.addAll(Trace.report());
        Path file = FabricLoader.getInstance().getGameDir().resolve(PROFILE_FILE);
        try {
            Files.write(file, lines);
        } catch (IOException e) {
            LOG.warn("phioffload: could not write {}", file, e);
        }
        return lines;
    }

    /** What the running server holds: its view and simulation distance and the overworld's loaded chunks. */
    private static String distances() {
        MinecraftServer server = running;
        if (server == null) {
            return "server: none running";
        }
        try {
            return "server: view distance " + server.getPlayerList().getViewDistance() + ", simulation distance "
                + server.getPlayerList().getSimulationDistance() + ", overworld chunks loaded "
                + server.overworld().getChunkSource().getLoadedChunksCount();
        } catch (RuntimeException e) {
            return "server: " + e;
        }
    }

    /** Runs 240-slice PolyGate AND eagerly initializes the 12 GiB GDDR5 WorldStore cache at server start. */
    private static String polyAndInitWorldstore() {
        String lib = NativeLib.path();
        if (lib == null) {
            return NativeLib.why();
        }
        Pvc.LOCK.lock();
        try (Pvc card = Pvc.open(lib, WINDOW)) {
            card.lock(10.0);
            PolyGate.Result r = PolyGate.run(card, 1048576, 240);
            String ws = DpRunner.initWorldstore(card);
            return r.line() + " | " + ws;
        } catch (RuntimeException e) {
            LOG.warn("phioffload: the card did not answer", e);
            return "the card did not answer: " + e.getMessage();
        } finally {
            Pvc.LOCK.unlock();
        }
    }

    /** The card's own polynomial operator as a self-test; under the card lock, since it stages data where the offload does. */
    private static PolyGate.Result poly() {
        String lib = NativeLib.path();
        if (lib == null) {
            return new PolyGate.Result(false, NativeLib.why());
        }
        Pvc.LOCK.lock();
        try (Pvc card = Pvc.open(lib, WINDOW)) {
            card.lock(10.0); // the window's own lock, for the whole exchange; close() frees it
            return PolyGate.run(card, 1048576, 240);
        } catch (RuntimeException e) {
            LOG.warn("phioffload: the card did not answer", e);
            return new PolyGate.Result(false, "the card did not answer: " + e.getMessage());
        } finally {
            Pvc.LOCK.unlock();
        }
    }
}
