package io.github.lasimeri.phioffload.card;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_FLOAT;
import static java.lang.foreign.ValueLayout.JAVA_INT;

import java.lang.foreign.MemorySegment;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.LinkedBlockingDeque;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.LongAdder;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * The one thread that talks to the card. Callers hand it tickets and go on, or wait on the ticket;
 * none of them ever holds the card. The thread takes whatever is waiting, puts it into ONE request
 * of the Perlin operator (one head, every ticket's records with that ticket's payload base and
 * output base added, the payloads behind them), runs it, copies each ticket's floats out and
 * releases the waiters. So the card works through a queue at its own pace, out of step with every
 * host thread, and a request carries as many chunks as were waiting when the card became free.
 *
 * Urgent tickets (a thread is blocked on them now) go to the front of the queue; tickets asked
 * ahead of need go to the back.
 */
public final class CardLink {

    public static final class Ticket {
        public final FillBlock block;
        public final float[] out;
        public final boolean urgent;
        private final CountDownLatch done = new CountDownLatch(1);
        private final long submitted = System.nanoTime();
        private volatile boolean ok;
        private volatile String error;

        private Ticket(FillBlock block, float[] out, boolean urgent) {
            this.block = block;
            this.out = out;
            this.urgent = urgent;
        }

        /** Waits for the card's floats. True when they are in out; false with the cause in error(). */
        public boolean await() {
            try {
                long deadline = System.nanoTime() + WAIT_SECONDS * 1_000_000_000L;
                while (!done.await(1, TimeUnit.SECONDS)) {
                    if (patient && !stopping) {
                        continue; // the host waits for the card, as long as the card takes
                    }
                    if (System.nanoTime() > deadline) {
                        error = "no answer within " + WAIT_SECONDS + " s";
                        return false;
                    }
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                error = "interrupted while waiting for the card";
                return false;
            }
            return ok;
        }

        public boolean finished() {
            return done.getCount() == 0;
        }

        public String error() {
            return error;
        }
    }

    private static final String WINDOW = System.getProperty("phioffload.window", "/dev/shm/phi-hostmem");
    private static final int SLICES = Integer.getInteger("phioffload.slices", 120);
    private static final int MAX_TICKETS = Integer.getInteger("phioffload.batchTickets", 64);
    private static final long MAX_FLOATS = Long.getLong("phioffload.batchFloats", 1L << 20);
    private static final int TRIES = 3;
    private static final long WAIT_SECONDS = 45;
    private static final double CALL_SECONDS = Double.parseDouble(System.getProperty("phioffload.callSeconds", "10"));
    private static final long SAY_EVERY_NS = 30_000_000_000L;
    private static final Logger LOG = LoggerFactory.getLogger("phioffload");
    /** No fallback to the host's code: a request is repeated until the card answers it. */
    private static volatile boolean patient;
    /** The server is closing: nothing waits for the card any longer than TRIES attempts. */
    private static volatile boolean stopping;

    private static final LinkedBlockingDeque<Ticket> QUEUE = new LinkedBlockingDeque<>();
    private static Thread thread;
    private static Pvc card;
    private static int[] merged = new int[16 * 1024];
    private static volatile String state = "card link: idle, no request yet";

    private static final LongAdder BATCHES = new LongAdder();
    private static final LongAdder TICKETS = new LongAdder();
    private static final LongAdder URGENT = new LongAdder();
    private static final LongAdder RECORDS = new LongAdder();
    private static final LongAdder FLOATS = new LongAdder();
    private static final LongAdder BYTES = new LongAdder();
    private static final LongAdder QUEUED_NS = new LongAdder();
    private static final LongAdder STAGE_NS = new LongAdder();
    private static final LongAdder CALL_NS = new LongAdder();
    private static final LongAdder COPY_NS = new LongAdder();
    private static final LongAdder CARD_COMPUTE_NS = new LongAdder();
    private static final LongAdder CARD_PULL_NS = new LongAdder();
    private static final LongAdder CARD_PUSH_NS = new LongAdder();
    private static final LongAdder CARD_TOTAL_NS = new LongAdder();
    private static final LongAdder RETRIES = new LongAdder();
    private static final LongAdder FAILED = new LongAdder();
    private static final LongAdder WAITS = new LongAdder();
    private static final LongAdder WAITED_NS = new LongAdder();

    private CardLink() {}

    /** Queues a finished block; out receives its floats. The caller keeps both until the ticket is finished. */
    public static Ticket submit(FillBlock block, float[] out, boolean urgent) {
        Ticket t = new Ticket(block, out, urgent);
        start();
        if (urgent) {
            QUEUE.addFirst(t);
        } else {
            QUEUE.addLast(t);
        }
        return t;
    }

    /** A ticket asked ahead of need is needed now: it moves to the front of the queue, unless the card already has it. */
    public static void hurry(Ticket t) {
        if (QUEUE.remove(t)) {
            QUEUE.addFirst(t);
        }
    }

    public static int waiting() {
        return QUEUE.size();
    }

    private static synchronized void start() {
        if (thread == null) {
            thread = new Thread(CardLink::run, "phioffload-card");
            thread.setDaemon(true);
            thread.start();
        }
    }

    private static long up(long v) {
        return (v + FillBlock.LINE - 1) & -FillBlock.LINE;
    }

    /** True when a request of these sizes stays inside the matrix data area. */
    private static boolean fits(long records, long payload, long floats) {
        long request = FillBlock.LINE + FillBlock.LINE * records + payload;
        return Pvc.roundUp(Pvc.OFF_DATA + request) + Pvc.roundUp(4 * floats) + Pvc.BLOCK <= Pvc.DATA_END;
    }

    private static void run() {
        List<Ticket> batch = new ArrayList<>();
        while (true) {
            Ticket first;
            try {
                first = QUEUE.takeFirst();
            } catch (InterruptedException e) {
                return;
            }
            batch.clear();
            batch.add(first);
            long records = first.block.recordCount();
            long payload = up(first.block.byteCount());
            long floats = first.block.outFloats();
            while (batch.size() < MAX_TICKETS) {
                Ticket t = QUEUE.pollFirst();
                if (t == null) {
                    break;
                }
                long r = records + t.block.recordCount();
                long p = payload + up(t.block.byteCount());
                long f = floats + t.block.outFloats();
                if (f > MAX_FLOATS || !fits(r, p, f)) {
                    QUEUE.addFirst(t);
                    break;
                }
                batch.add(t);
                records = r;
                payload = p;
                floats = f;
            }
            String error = fits(records, payload, floats) ? null
                : "a request of " + payload + " bytes and " + floats + " floats is larger than the card's data area";
            if (error == null) {
                error = persist(batch, (int) records, payload, floats);
            }
            for (Ticket t : batch) {
                t.error = error;
                t.ok = error == null;
                t.done.countDown();
            }
            if (error != null) {
                FAILED.add(batch.size());
                state = "card link: last failure: " + error;
            } else if (FAILED.sum() == 0) {
                state = "card link: answering";
            }
        }
    }

    /**
     * Runs the batch until the card has answered it. Without patience that is TRIES attempts. With it (no fallback to
     * the host's code) it is for as long as the card takes, one attempt a second on a fresh connection, said in the
     * log every 30 s; only a stopping server ends the wait. Null, or why it gave up.
     */
    private static String persist(List<Ticket> batch, int records, long payload, long floats) {
        long since = 0;
        long said = 0;
        for (int attempt = 1;; attempt++) {
            String error = exchange(batch, records, payload, floats);
            long now = System.nanoTime();
            if (error == null) {
                if (since != 0) {
                    WAITED_NS.add(now - since);
                    LOG.info("phioffload: the card answers again after {} s; generation goes on", (now - since) / 1_000_000_000L);
                }
                return null;
            }
            drop();
            boolean wait = patient && !stopping;
            if (!wait && attempt >= TRIES) {
                return error;
            }
            RETRIES.increment();
            if (!wait) {
                state = "card link: retrying after: " + error;
                continue;
            }
            if (since == 0) {
                since = now;
                WAITS.increment();
            }
            state = "card link: WAITING for the card for " + (now - since) / 1_000_000_000L + " s, the host does not take over: " + error;
            if (said == 0 || now - said > SAY_EVERY_NS) {
                said = now;
                LOG.warn("phioffload: the card does not answer ({}); world generation waits for it: {} tickets in this request, {} queued behind it",
                    error, batch.size(), QUEUE.size());
            }
            try {
                Thread.sleep(1000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return error;
            }
        }
    }

    /** After a failure the connection is given up; the next attempt opens the window again, so a worker that came back is found. */
    private static void drop() {
        Pvc.LOCK.lock();
        try {
            if (card != null) {
                Pvc old = card;
                card = null;
                old.close();
            }
        } catch (RuntimeException e) {
            state = "card link: closing the old connection failed: " + e.getMessage();
        } finally {
            Pvc.LOCK.unlock();
        }
    }

    /** One request for the whole batch; null, or why it failed. */
    private static String exchange(List<Ticket> batch, int records, long payload, long floats) {
        long t0 = System.nanoTime();
        Pvc.LOCK.lock();
        try {
            if (card == null) {
                String lib = NativeLib.path();
                if (lib == null) {
                    return NativeLib.why();
                }
                card = Pvc.open(lib, WINDOW);
            }
            card.lock(CALL_SECONDS);
            try {
                MemorySegment window = card.window();
                long reqOff = Pvc.OFF_DATA;
                long recOff = reqOff + FillBlock.LINE;
                long firstPayload = FillBlock.LINE + (long) FillBlock.LINE * records;
                long total = firstPayload + payload;
                long outOff = Pvc.roundUp(reqOff + total);
                if (merged.length < 16 * records) {
                    merged = new int[32 * records];
                }
                // The records of all tickets, one from each in turn: every ticket's are sorted largest first, so the
                // whole list is close to sorted, and the card deals it to its threads one record after another.
                int[] m = merged;
                int r = 0;
                int n = batch.size();
                long[] base = new long[n];
                int[] outBase = new int[n];
                long pb = firstPayload;
                int ob = 0;
                int deepest = 0;
                for (int k = 0; k < n; k++) {
                    FillBlock b = batch.get(k).block;
                    base[k] = pb;
                    outBase[k] = ob;
                    pb += up(b.byteCount());
                    ob += b.outFloats();
                    deepest = Math.max(deepest, b.recordCount());
                }
                for (int i = 0; i < deepest; i++) {
                    for (int k = 0; k < n; k++) {
                        FillBlock b = batch.get(k).block;
                        if (i >= b.recordCount()) {
                            continue;
                        }
                        int[] src = b.records();
                        int s = FillBlock.REC * i;
                        int d = 16 * r++;
                        int add = (int) base[k];
                        m[d] = src[s] + add;
                        m[d + 1] = src[s + 1];
                        m[d + 2] = src[s + 2];
                        m[d + 3] = src[s + 3];
                        m[d + 4] = src[s + 4];
                        m[d + 5] = src[s + 5];
                        m[d + 6] = src[s + 6] + add;
                        m[d + 7] = src[s + 7] + add;
                        m[d + 8] = src[s + 8] + add;
                        m[d + 9] = src[s + 9] + outBase[k];
                        m[d + 10] = 0;
                        m[d + 11] = 0;
                        m[d + 12] = 0;
                        m[d + 13] = 0;
                        m[d + 14] = 0;
                        m[d + 15] = 0;
                    }
                }
                window.set(JAVA_INT, reqOff, FillBlock.MAGIC);
                window.set(JAVA_INT, reqOff + 4, FillBlock.VERSION);
                window.set(JAVA_INT, reqOff + 8, records);
                window.set(JAVA_INT, reqOff + 12, (int) floats);
                window.set(JAVA_INT, reqOff + 16, FillBlock.LINE);
                window.set(JAVA_INT, reqOff + 20, (int) total);
                MemorySegment.copy(m, 0, window, JAVA_INT, recOff, 16 * records);
                for (int k = 0; k < n; k++) {
                    FillBlock b = batch.get(k).block;
                    MemorySegment.copy(b.bytes(), 0, window, JAVA_BYTE, reqOff + base[k], b.byteCount());
                }
                long t1 = System.nanoTime();
                Pvc.Reply rep = card.call(Pvc.K_MC_PERLIN, SLICES, records, 4 * floats, outOff, reqOff, total, CALL_SECONDS);
                long t2 = System.nanoTime();
                if (rep.status() != 0) {
                    return "the card answered status " + rep.status() + " to a request of " + records + " records";
                }
                for (int k = 0; k < n; k++) {
                    Ticket t = batch.get(k);
                    MemorySegment.copy(window, JAVA_FLOAT, outOff + 4L * outBase[k], t.out, 0, t.block.outFloats());
                }
                long t3 = System.nanoTime();
                BATCHES.increment();
                TICKETS.add(n);
                RECORDS.add(records);
                FLOATS.add(floats);
                BYTES.add(total);
                STAGE_NS.add(t1 - t0);
                CALL_NS.add(t2 - t1);
                COPY_NS.add(t3 - t2);
                CARD_COMPUTE_NS.add(rep.computeNs());
                CARD_PULL_NS.add(rep.pullNs());
                CARD_PUSH_NS.add(rep.pushNs());
                CARD_TOTAL_NS.add(rep.totalNs());
                for (Ticket t : batch) {
                    QUEUED_NS.add(t0 - t.submitted);
                    if (t.urgent) {
                        URGENT.increment();
                    }
                }
                return null;
            } finally {
                card.unlock();
            }
        } catch (RuntimeException e) {
            return "the card did not answer: " + e.getMessage();
        } finally {
            Pvc.LOCK.unlock();
        }
    }

    /** True: a request is repeated until the card answers (the host waits). False: it fails after TRIES attempts. */
    public static void patient(boolean wait) {
        patient = wait;
    }

    public static void stopping(boolean now) {
        stopping = now;
    }

    public static boolean stopping() {
        return stopping;
    }

    public static long retries() {
        return RETRIES.sum();
    }

    public static long batches() {
        return BATCHES.sum();
    }

    public static List<String> report() {
        List<String> out = new ArrayList<>();
        long b = Math.max(1, BATCHES.sum());
        long t = Math.max(1, TICKETS.sum());
        out.add(state);
        out.add(String.format("card requests %d carrying %d tickets (%.2f a request; %d of them urgent), %.1f records and %.0f floats a request; waiting now %d; retries %d, tickets failed %d",
            BATCHES.sum(), TICKETS.sum(), (double) TICKETS.sum() / b, URGENT.sum(), (double) RECORDS.sum() / b, (double) FLOATS.sum() / b,
            QUEUE.size(), RETRIES.sum(), FAILED.sum()));
        out.add(String.format("card request, host side: stage %.3f ms, round trip %.3f ms, copy out %.3f ms; a ticket waited %.3f ms in the queue; %.1f kB in a request",
            STAGE_NS.sum() / 1e6 / b, CALL_NS.sum() / 1e6 / b, COPY_NS.sum() / 1e6 / b, QUEUED_NS.sum() / 1e6 / t, BYTES.sum() / 1e3 / b));
        out.add(String.format("card request, the card's own clocks: total %.3f ms = pull %.3f + compute %.3f + push %.3f + rest %.3f",
            CARD_TOTAL_NS.sum() / 1e6 / b, CARD_PULL_NS.sum() / 1e6 / b, CARD_COMPUTE_NS.sum() / 1e6 / b, CARD_PUSH_NS.sum() / 1e6 / b,
            (CARD_TOTAL_NS.sum() - CARD_PULL_NS.sum() - CARD_COMPUTE_NS.sum() - CARD_PUSH_NS.sum()) / 1e6 / b));
        out.add(String.format("card link: waited for the card %d times, %.1f s in all; %s", WAITS.sum(), WAITED_NS.sum() / 1e9,
            patient ? "the host waits for the card, it never takes over" : "a request fails after " + TRIES + " attempts"));
        return out;
    }
}
