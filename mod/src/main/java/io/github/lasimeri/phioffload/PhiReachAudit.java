package io.github.lasimeri.phioffload;

import io.github.lasimeri.phioffload.limits.Limits;
import it.unimi.dsi.fastutil.longs.LongSet;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicInteger;
import net.minecraft.SharedConstants;
import net.minecraft.server.Bootstrap;
import net.minecraft.server.level.ChunkHolder;
import net.minecraft.server.level.ChunkTaskPriorityQueue;
import net.minecraft.server.level.ChunkTracker;
import net.minecraft.server.level.DistanceManager;
import net.minecraft.world.level.ChunkPos;
import net.minecraft.world.level.TicketStorage;

/**
 * The build's reach gate: the game's own DistanceManager, built with the raised view distance
 * limit, one player position given to its player tracker, its updates run. That files a task for
 * every chunk in reach under the chunk's distance from the player, which is the path that killed
 * the worker threads on 2026-11-14 (ChunkTaskPriorityQueue.submit, an index past the 46 lanes).
 * Counted: the exceptions, the chunks left in the queue's lanes, the chunks the dispatcher holds in execution.
 */
final class PhiReachAudit {
    private PhiReachAudit() {}

    /** True when the outcome is the wanted one: no exception and every chunk filed, or, for the control, the crash. */
    static boolean run(int limit, boolean control) throws ReflectiveOperationException {
        SharedConstants.tryDetectVersion();
        Bootstrap.bootStrap();
        int reach = Limits.setMaxViewDistance(limit);
        List<Throwable> errors = Collections.synchronizedList(new ArrayList<>());
        AtomicInteger ran = new AtomicInteger();
        Executor dispatch = task -> {
            try {
                task.run();
            } catch (Throwable t) {
                errors.add(t);
            }
        };
        Executor main = task -> {
            ran.incrementAndGet();
            try {
                task.run();
            } catch (Throwable t) {
                errors.add(t);
            }
        };
        DistanceManager manager = new DistanceManager(new TicketStorage(), dispatch, main) {
            @Override
            protected boolean isChunkToRemove(long pos) {
                return false;
            }

            @Override
            protected ChunkHolder getChunk(long pos) {
                return null;
            }

            @Override
            protected ChunkHolder updateChunkScheduling(long pos, int level, ChunkHolder holder, int oldLevel) {
                return holder;
            }
        };
        Object tracker = field(DistanceManager.class, "playerTicketManager").get(manager);
        Method setView = tracker.getClass().getDeclaredMethod("updateViewDistance", int.class);
        Method update = ChunkTracker.class.getDeclaredMethod("update", long.class, int.class, boolean.class);
        Method runAll = tracker.getClass().getDeclaredMethod("runAllUpdates");
        setView.setAccessible(true);
        update.setAccessible(true);
        runAll.setAccessible(true);
        try {
            setView.invoke(tracker, reach);
            update.invoke(tracker, new ChunkPos(0, 0).pack(), 0, true);
            runAll.invoke(tracker);
        } catch (ReflectiveOperationException e) {
            errors.add(e.getCause() == null ? e : e.getCause());
        }
        // the queue inside the manager's dispatcher, and what its lanes hold
        Object dispatcher = field(DistanceManager.class, "ticketDispatcher").get(manager);
        Object queue = null;
        for (Class<?> c = dispatcher.getClass(); c != null && queue == null; c = c.getSuperclass()) {
            for (Field f : c.getDeclaredFields()) {
                if (f.getType() == ChunkTaskPriorityQueue.class) {
                    f.setAccessible(true);
                    queue = f.get(dispatcher);
                }
            }
        }
        // the chunks the dispatcher holds in execution (its throttle admits a few at a time): its own set of positions
        long executing = 0;
        for (Class<?> c = dispatcher.getClass(); c != null; c = c.getSuperclass()) {
            for (Field f : c.getDeclaredFields()) {
                if (LongSet.class.isAssignableFrom(f.getType())) {
                    f.setAccessible(true);
                    executing += ((LongSet) f.get(dispatcher)).size();
                }
            }
        }
        long queued = 0;
        long last = 0;
        int lanes = 0;
        if (queue != null) {
            List<?> perLane = (List<?>) field(ChunkTaskPriorityQueue.class, "queuesPerPriority").get(queue);
            lanes = perLane.size();
            for (int i = 0; i < lanes; i++) {
                int n = ((Map<?, ?>) perLane.get(i)).size();
                queued += n;
                last = i == lanes - 1 ? n : last;
            }
        }
        long inReach = (long) (2 * reach + 1) * (2 * reach + 1);
        long beyondLanes = reach < lanes - 1 ? 0 : inReach - (long) (2 * (lanes - 2) + 1) * (2 * (lanes - 2) + 1);
        Throwable first = errors.isEmpty() ? null : errors.get(0);
        System.out.println("PHIOFFLOAD AUDIT reach " + reach + ": exceptions " + errors.size() + (first == null ? "" : " (first: " + first + ")")
            + "; lanes " + lanes + "; chunks filed " + queued + " + in execution " + executing + " = " + (queued + executing) + " (executor calls " + ran.get() + ")"
            + ", in reach " + inReach + "; last lane holds " + last + ", chunks at a distance of " + (lanes - 1) + " or more: " + beyondLanes);
        if (control) {
            boolean reproduced = first instanceof ArrayIndexOutOfBoundsException;
            System.out.println("PHIOFFLOAD AUDIT control (lanes left unfolded): the crash was " + (reproduced ? "reproduced" : "NOT reproduced"));
            return reproduced;
        }
        return errors.isEmpty() && queued + executing == inReach;
    }

    private static Field field(Class<?> owner, String name) throws NoSuchFieldException {
        Field f = owner.getDeclaredField(name);
        f.setAccessible(true);
        return f;
    }
}
