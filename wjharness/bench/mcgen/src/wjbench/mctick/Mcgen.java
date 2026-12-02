package wjbench.mctick;

import com.mojang.serialization.Dynamic;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.List;
import net.minecraft.SharedConstants;
import net.minecraft.commands.Commands;
import net.minecraft.core.BlockPos;
import net.minecraft.core.Registry;
import net.minecraft.core.registries.Registries;
import net.minecraft.server.Bootstrap;
import net.minecraft.server.WorldLoader;
import net.minecraft.server.WorldStem;
import net.minecraft.server.level.ChunkLevel;
import net.minecraft.server.level.FullChunkStatus;
import net.minecraft.server.level.ServerChunkCache;
import net.minecraft.server.level.Ticket;
import net.minecraft.server.level.ServerLevel;
import net.minecraft.server.level.TicketType;
import net.minecraft.server.packs.repository.PackRepository;
import net.minecraft.server.packs.repository.ServerPacksSource;
import net.minecraft.server.permissions.LevelBasedPermissionSet;
import net.minecraft.util.Util;
import net.minecraft.world.level.ChunkPos;
import net.minecraft.world.level.WorldDataConfiguration;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.chunk.LevelChunk;
import net.minecraft.world.level.chunk.status.ChunkStatus;
import net.minecraft.world.level.chunk.storage.RegionFileVersion;
import net.minecraft.world.level.dimension.LevelStem;
import net.minecraft.world.level.levelgen.Heightmap;
import net.minecraft.world.level.storage.LevelDataAndDimensions;
import net.minecraft.world.level.storage.LevelStorageSource;
import net.minecraft.world.level.storage.LevelSummary;

/*
 * mcgen: Minecraft 26.2's world generation as a fixed-work benchmark, a sibling of mctick (wjharness/bench/README.md).
 * It loads the 262n save (for its seed, registries and datapacks; no player joins) and generates new chunks to FULL
 * along a corridor of fresh terrain, through the server's own chunk system: tickets, ChunkMap's generation pyramid
 * (structure starts and references, biomes, noise, surface, carvers, features, light, spawn, full), the light engine,
 * then unloading behind the corridor. A batch adds a loading ticket to each chunk of the next `chunks` positions
 * (columns of `width` chunks, advancing in +x from chunk (x0, z0)) and runs server ticks and their tasks until every
 * one of them is FULL; then the previous batch's tickets go.
 *
 *   java -cp <26.2 client.jar + libraries + mcgen's classes> wjbench.mctick.Mcgen [warmupBatches] [chunks] [batches] [status]
 *
 * System properties: mctick.world (required) / mctick.work as mctick's; mcgen.warmup / mcgen.chunks / mcgen.batches
 * (the positional args win), mcgen.status (full: the status a batch's chunks are brought to; a lower one, e.g. noise,
 * runs the pyramid only up to it, so the per-chunk cost of each step is the difference between two runs -- a phase split
 * that does not depend on any arm's profiler or inlining), mcgen.width (16), mcgen.x0 (2500: 40,000 blocks out, far past the save's generated
 * area), mcgen.z0 (0).
 *
 * Every arm does the same work on ONE thread. TeaVM runs every executor on this thread already; on the JVM arms
 * Util.backgroundExecutor()'s tasks run here for the whole generation phase (src-jvm's GenPool says how). The IO pool
 * keeps its threads (GenPool says why). No chunk is saved: after each batch, outside its timing, every chunk around the
 * corridor's front is marked saved (markSaved), so ChunkMap.save returns at its tryMarkSaved test when the chunk
 * unloads; the window holds generation, lighting and the chunk system, not serialization or IO.
 *
 * Output, in j2d/run's shapes (the per-unit figure is a chunk):
 *   [bench] batch i/N: <ms> ms (<ms/chunk> ms/chunk; rounds R; tick <ms>)
 *   [bench] mean <ms/chunk> ms/chunk over <chunks> chunks; best batch <ms/chunk>
 *   [bench] checksum <long>   the biomes of every generated chunk (4 x 4 x 4 noise-biome samples a chunk)
 *   [mcgen] surface digest <long>   the surface of every generated chunk (height and top block a column)
 * The checksum is the gate: biomes come from the seed and the climate noise alone, so it must agree between runs and
 * arms (2026-11-30: HotSpot twice). The surface digest does NOT agree between two HotSpot runs (3 of 10 batches did):
 * features that cross a chunk border land in generation order, and on the JVM arms IO completions arrive from the IO
 * pool's threads at their own times; it says something only when it does agree.
 */
public final class Mcgen {
    private Mcgen() {
    }

    /* -Dmcgen.digests=true: a digest line per batch, to find where two arms' worlds part */
    static final boolean DIGESTS = Boolean.getBoolean("mcgen.digests");

    public static void main(String[] args) throws Exception {
        GenPool.init();
        try {
            run(args);
        } catch (Throwable t) {
            Mctick.log("[mcgen] FAILED: " + t);
            for (Throwable c = t.getCause(); c != null && c != c.getCause(); c = c.getCause()) {
                Mctick.log("[mcgen]   caused by " + c);
            }
            t.printStackTrace();
            throw t;
        }
    }

    private static void run(String[] args) throws Exception {
        Platform.init();
        int warmup = intArg(args, 0, "mcgen.warmup", 60);
        int chunks = intArg(args, 1, "mcgen.chunks", 16);
        int batches = intArg(args, 2, "mcgen.batches", 30);
        int width = Integer.getInteger("mcgen.width", 16);
        int x0 = Integer.getInteger("mcgen.x0", 2500);
        int z0 = Integer.getInteger("mcgen.z0", 0);
        String status = args != null && args.length > 3 ? args[3] : System.getProperty("mcgen.status", "full");   // resolved after Bootstrap
        if (chunks % width != 0) {
            throw new IllegalArgumentException("chunks per batch (" + chunks + ") must be a multiple of the width (" + width + ")");
        }
        String worldProp = System.getProperty("mctick.world");
        if (worldProp == null) {
            throw new IllegalArgumentException("set -Dmctick.world=<save directory>");
        }
        Path world = Paths.get(worldProp);
        Path work = System.getProperty("mctick.work") != null ? Paths.get(System.getProperty("mctick.work"))
                : Files.createTempDirectory("mcgen");
        long t0 = System.nanoTime();
        log("[mcgen] platform " + Platform.NAME + "; schedule warmup=" + warmup + " batches, then " + batches + " batches of "
                + chunks + " chunks to " + status + "; corridor " + width + " chunks wide from chunk (" + x0 + ", " + z0 + ") in +x");

        String levelName = world.getFileName().toString();
        Path saves = work.resolve("saves");
        Mctick.copyTree(world, saves.resolve(levelName));
        log("[mcgen] save copied to " + saves.resolve(levelName) + " in " + msSince(t0) + " ms");

        SharedConstants.tryDetectVersion();
        log("[mcgen] game version " + SharedConstants.getCurrentVersion().id());
        Bootstrap.bootStrap();
        log("[mcgen] bootstrap done at " + msSince(t0) + " ms");
        ChunkStatus target = ChunkStatus.byName(status);
        // entity and POI region writes still happen (chunk saves do not, see markSaved): uncompressed on every arm
        RegionFileVersion.configure("none");

        LevelStorageSource source = LevelStorageSource.createDefault(saves);
        LevelStorageSource.LevelStorageAccess access = source.createAccess(levelName);
        Dynamic<?> unfixed = access.getUnfixedDataTagWithFallback();
        LevelSummary summary = access.fixAndGetSummaryFromTag(unfixed);
        if (summary.requiresManualConversion() || !summary.isCompatible()) {
            throw new IllegalStateException("save is not loadable by this version: " + summary);
        }
        Dynamic<?> levelData = net.minecraft.util.datafix.DataFixers.getFileFixer()
                .fix(access, unfixed, new net.minecraft.util.worldupdate.UpgradeProgress());
        PackRepository packs = ServerPacksSource.createPackRepository(access);
        WorldDataConfiguration dataConfig = LevelStorageSource.readDataConfig(levelData);
        WorldLoader.InitConfig init = new WorldLoader.InitConfig(new WorldLoader.PackConfig(packs, dataConfig, false, false),
                Commands.CommandSelection.INTEGRATED, LevelBasedPermissionSet.GAMEMASTER);
        WorldStem stem = Util.blockUntilDone(executor -> WorldLoader.load(init, context -> {
            Registry<LevelStem> dims = context.datapackDimensions().lookupOrThrow(Registries.LEVEL_STEM);
            LevelDataAndDimensions data = LevelStorageSource.getLevelDataAndDimensions(access, levelData,
                    context.dataConfiguration(), dims, context.datapackWorldgen());
            return new WorldLoader.DataLoadOutput<>(data.worldDataAndGenSettings(), data.dimensions().dimensionsRegistryAccess());
        }, WorldStem::new, Util.backgroundExecutor(), executor)).get();
        log("[mcgen] datapacks and registries loaded at " + msSince(t0) + " ms");

        GenServer server = new GenServer(Thread.currentThread(), access, packs, stem, OfflineServices.create(), 12, 12);
        server.initServer();
        // not setAutoSave(false): that sets every level's noSave, and ChunkMap.tick skips unloading while noSave is set.
        // Autosave comes every 6000 ticks; a run is ~1 tick a batch.
        ServerLevel level = server.overworld();
        log("[mcgen] levels loaded at " + msSince(t0) + " ms; overworld seed " + level.getSeed() + ", "
                + level.getChunkSource().getLoadedChunksCount() + " chunks loaded");

        // ---- from here every background task runs on this thread
        GenPool.capture();
        Corridor corridor = new Corridor(server, level, width, chunks, x0, z0, target);
        // what the server's start left behind (spawn-area loads, their timeouts) is settled before the first batch
        for (int i = 0; i < 200; ++i) {
            corridor.round();
        }
        log("[mcgen] settled at " + msSince(t0) + " ms: " + corridor.state());

        long tw = System.nanoTime();
        for (int i = 1; i <= warmup; ++i) {
            corridor.prewarm();
            corridor.next();
            long d = corridor.finish();
            if (DIGESTS) {
                log("[mcgen] digest w" + i + " surface " + d + " biomes " + corridor.biomes);
            }
            if (i % 10 == 0 || i == warmup) {
                log("[mcgen] warmup batch " + i + "/" + warmup + ": " + String.format("%.3f", (System.nanoTime() - tw) / 1e6 / (i * chunks))
                        + " ms/chunk so far; " + corridor.state());
            }
        }
        log("[bench] warmup " + warmup + " batches (" + warmup * chunks + " chunks) in " + msSince(tw) + " ms");

        long best = Long.MAX_VALUE;
        long total = 0;
        for (int b = 1; b <= batches; ++b) {
            corridor.tickNanos = 0;
            int r0 = corridor.rounds;
            corridor.prewarm();
            long start = System.nanoTime();
            corridor.next();
            long nanos = System.nanoTime() - start;
            long d = corridor.finish();
            if (DIGESTS) {
                log("[mcgen] digest b" + b + " surface " + d + " biomes " + corridor.biomes);
            }
            total += nanos;
            best = Math.min(best, nanos);
            log("[bench] batch " + b + "/" + batches + ": " + nanos / 1e6 + " ms (" + nanos / 1e6 / chunks + " ms/chunk; rounds "
                    + (corridor.rounds - r0) + "; tick " + corridor.tickNanos / 1e6 + " ms)");
        }
        log("[bench] mean " + total / 1e6 / (chunks * batches) + " ms/chunk over " + chunks * batches + " chunks; best batch "
                + best / 1e6 / chunks);
        GenPool.afterWindow();
        log("[mcgen] end state: " + corridor.state());
        log("[mcgen] " + GenPool.stats() + "; " + Platform.backgroundStats() + "; waits drained " + server.waitsDrained);
        log("[mcgen] corridor region files: " + regionBytes(saves.resolve(levelName), x0) + " (chunk saves would grow these)");
        log("[mcgen] surface digest " + corridor.digest);
        log("[bench] checksum " + corridor.biomes);
        GenPool.releaseWorker();
        Platform.exit(0);
    }

    /* The corridor: batches of new chunks in +x, each FULL before the next starts; the batch before last is released. */
    static final class Corridor {
        static final int MAX_ROUNDS = 5000;
        final GenServer server;
        final ServerLevel level;
        final ServerChunkCache cache;
        final int width;
        final int cols;
        final int z0;
        final int firstX;
        int nextX;
        List<ChunkPos> previous = new ArrayList<>();
        List<ChunkPos> current = new ArrayList<>();
        final int reach;
        long digest;
        long biomes;
        long generated;
        long marked;
        int rounds;
        long tickNanos;

        final ChunkStatus target;
        final int ticketLevel;

        Corridor(GenServer server, ServerLevel level, int width, int chunks, int x0, int z0, ChunkStatus target) {
            this.target = target;
            this.ticketLevel = ChunkLevel.byStatus(target);
            this.server = server;
            this.level = level;
            this.cache = level.getChunkSource();
            this.width = width;
            this.cols = chunks / width;
            this.nextX = x0;
            this.firstX = x0;
            this.z0 = z0;
            // how far a FULL chunk's generation reaches: the chunks it brings to EMPTY or beyond
            this.reach = net.minecraft.world.level.chunk.status.ChunkPyramid.GENERATION_PYRAMID
                    .getStepTo(net.minecraft.world.level.chunk.status.ChunkStatus.FULL)
                    .getAccumulatedRadiusOf(net.minecraft.world.level.chunk.status.ChunkStatus.EMPTY);
        }

        void next() {
            List<ChunkPos> batch = new ArrayList<>(cols * width);
            for (int c = 0; c < cols; ++c) {
                for (int z = 0; z < width; ++z) {
                    ChunkPos p = new ChunkPos(nextX + c, z0 + z);
                    batch.add(p);
                    cache.addTicket(new Ticket(TicketType.PLAYER_LOADING, ticketLevel), p);
                }
            }
            nextX += cols;
            int r = 0;
            if (target != ChunkStatus.FULL) {
                // a ticket below FULL keeps a chunk but does not generate it (ChunkMap generates partial chunks only as a
                // FULL chunk's dependencies): request the status as getChunkFutureMainThread does, without its blocking
                // wait -- one round makes the tickets' holders, then each holder schedules its generation task
                round();
                ++r;
                for (ChunkPos p : batch) {
                    net.minecraft.server.level.ChunkHolder h = cache.chunkMap.getUpdatingChunkIfPresent(ChunkPos.pack(p.x(), p.z()));
                    if (h != null) {
                        h.scheduleChunkGenerationTask(target, cache.chunkMap);
                    }
                }
            }
            while (!allFull(batch)) {
                if (r == 2000) {
                    log("[mcgen] batch at chunk x " + (nextX - cols) + " not FULL after 2000 rounds: " + statuses(batch) + "; " + state() + "; " + GenPool.stats());
                }
                if (++r > MAX_ROUNDS) {
                    throw new IllegalStateException("batch at chunk x " + (nextX - cols) + " not FULL after " + MAX_ROUNDS
                            + " rounds: " + state());
                }
                round();
            }
            rounds += r;
            current = batch;
        }

        /* After a batch, outside its timing: release the batch before it, digest this one, mark the band saved. */
        long finish() {
            for (ChunkPos p : previous) {
                // removal matches type and level: radius is FULL's level minus the ticket's
                cache.removeTicketWithRadius(TicketType.PLAYER_LOADING, p, ChunkLevel.byStatus(FullChunkStatus.FULL) - ticketLevel);
            }
            previous = current;
            long d = 0;
            for (ChunkPos p : current) {
                if (target == ChunkStatus.FULL) {
                    d += surface(cache.getChunkNow(p.x(), p.z()), p);
                }
                if (target.isOrAfter(ChunkStatus.BIOMES)) {
                    biomes += biomes(cache.chunkMap.getUpdatingChunkIfPresent(ChunkPos.pack(p.x(), p.z())).getLatestChunk(), p);
                }
            }
            digest += d;
            generated += current.size();
            markSaved(nextX - 3 * cols - reach - 2, nextX + reach + 1);
            return d;
        }

        /* Every chunk loaded in columns [fromX, toX] of the corridor's band is marked saved, so it unloads without being
         * serialized. Only chunks within reach of the front change after a batch, and a chunk unloads only once it is out
         * of reach of every remaining ticket, so marking the band after each batch covers every chunk before it goes.
         * marked counts chunks that WERE unsaved: the saves this skips. */
        void markSaved(int fromX, int toX) {
            for (int x = fromX; x <= toX; ++x) {
                for (int z = z0 - reach - 1; z <= z0 + width + reach; ++z) {
                    net.minecraft.server.level.ChunkHolder h = cache.chunkMap.getUpdatingChunkIfPresent(ChunkPos.pack(x, z));
                    net.minecraft.world.level.chunk.ChunkAccess c = h == null ? null : h.getLatestChunk();
                    if (c != null && c.tryMarkSaved()) {
                        ++marked;
                    }
                }
            }
        }

        /* One server tick, then its tasks and the bench-thread queue until both are empty: what the server thread does
         * between ticks, with every background task on it. */
        void round() {
            long t = System.nanoTime();
            server.tickOnce(() -> true);
            tickNanos += System.nanoTime() - t;
            server.runTasks();
            for (int k = 0; drainAll() > 0 && k < 1000; ++k) {
                server.runTasks();
            }
        }

        /* IOWorker's old-chunk cache (one entry a region file) for every region this batch's generation can look at, filled
         * before the batch: Blender.of asks isOldChunkAround at biomes and noise, and a miss joins a background task
         * (GenPool says why that must not happen on this thread). A hit is a map lookup. */
        void prewarm() throws InterruptedException {
            ChunkPos center = new ChunkPos(nextX + cols / 2, z0 + width / 2);
            int radius = reach + Math.max(cols, width) + 8;
            GenPool.offThread(() -> cache.chunkMap.isOldChunkAround(center, radius));
        }

        /* each position's latest status and its holder's full status, for a batch that does not finish */
        String statuses(List<ChunkPos> batch) {
            java.util.Map<String, Integer> by = new java.util.TreeMap<>();
            for (ChunkPos p : batch) {
                net.minecraft.server.level.ChunkHolder h = cache.chunkMap.getUpdatingChunkIfPresent(ChunkPos.pack(p.x(), p.z()));
                String k = h == null ? "no holder" : (h.getLatestStatus() + "/" + h.getFullStatus() + "/ticket " + h.getTicketLevel());
                by.merge(k, 1, Integer::sum);
            }
            return by.toString();
        }

        boolean allFull(List<ChunkPos> batch) {
            for (ChunkPos p : batch) {
                if (target == ChunkStatus.FULL) {
                    if (cache.getChunkNow(p.x(), p.z()) == null) {
                        return false;
                    }
                } else {
                    ChunkStatus s = cache.chunkMap.getLatestStatus(ChunkPos.pack(p.x(), p.z()));
                    if (s == null || !s.isOrAfter(target)) {
                        return false;
                    }
                }
            }
            return true;
        }

        String state() {
            net.minecraft.server.level.ChunkHolder old = cache.chunkMap.getUpdatingChunkIfPresent(ChunkPos.pack(firstX, z0));
            String o = old == null ? "gone" : old.getLatestStatus() + "/" + old.getFullStatus() + "/ticket " + old.getTicketLevel()
                    + "; distance manager " + cache.chunkMap.getDistanceManager().getDebugStatus();
            return "first chunk " + o + "; generated " + generated + ", loaded " + cache.getLoadedChunksCount() + " (overworld), rounds " + rounds
                    + ", marked saved " + marked + ", reach " + reach;
        }
    }

    static int drainAll() {
        return GenPool.drain() + Platform.drainBackground();
    }

    /* bytes in the overworld's region files at or past the corridor's first region: what unload saves wrote there */
    static String regionBytes(Path save, int x0) {
        Path dir = save.resolve("dimensions").resolve("minecraft").resolve("overworld").resolve("region");
        long bytes = 0;
        int files = 0;
        try (java.util.stream.Stream<Path> s = Files.list(dir)) {
            for (Path f : (Iterable<Path>) s::iterator) {
                String[] parts = f.getFileName().toString().split("\\.");
                if (parts.length == 4 && Integer.parseInt(parts[1]) >= x0 >> 5) {
                    ++files;
                    bytes += Files.size(f);
                }
            }
        } catch (Exception e) {
            return "unreadable (" + e + ")";
        }
        return files + " files, " + bytes + " bytes";
    }

    /* per column: the WORLD_SURFACE height and the block below it, mixed with the column's position; summed */
    static long surface(LevelChunk chunk, ChunkPos p) {
        long h = 0;
        for (int x = 0; x < 16; ++x) {
            for (int z = 0; z < 16; ++z) {
                int y = chunk.getHeight(Heightmap.Types.WORLD_SURFACE, x, z) - 1;
                int id = Block.getId(chunk.getBlockState(new BlockPos(p.x() * 16 + x, y, p.z() * 16 + z)));
                long v = ((long) y * 65599L + id) * 0x9E3779B97F4A7C15L ^ ((long) p.x() * 0x632BE59BD9B4E019L + (long) p.z() * 31L + x * 16L + z);
                h += v * 0xC2B2AE3D27D4EB4FL + (v >>> 29);
            }
        }
        return h;
    }

    /* 4 x 4 quarts at four heights: each sample's biome name, mixed with its position; summed */
    static long biomes(net.minecraft.world.level.chunk.ChunkAccess chunk, ChunkPos p) {
        long h = 0;
        for (int qy : new int[] { -12, 0, 16, 40 }) {
            for (int qx = 0; qx < 4; ++qx) {
                for (int qz = 0; qz < 4; ++qz) {
                    int name = chunk.getNoiseBiome(p.x() * 4 + qx, qy, p.z() * 4 + qz).getRegisteredName().hashCode();
                    long v = ((long) name * 0x9E3779B97F4A7C15L) ^ ((long) p.x() * 0x632BE59BD9B4E019L + (long) p.z() * 977L + qx * 64L + qz * 4L + qy);
                    h += v * 0xC2B2AE3D27D4EB4FL + (v >>> 31);
                }
            }
        }
        return h;
    }

    static void log(String line) {
        Mctick.log(line);
    }

    private static long msSince(long t0) {
        return (System.nanoTime() - t0) / 1000000L;
    }

    private static int intArg(String[] args, int index, String property, int fallback) {
        if (args != null && index < args.length) {
            try {
                return Integer.parseInt(args[index]);
            } catch (NumberFormatException e) {
                return fallback;
            }
        }
        return Integer.getInteger(property, fallback);
    }
}
