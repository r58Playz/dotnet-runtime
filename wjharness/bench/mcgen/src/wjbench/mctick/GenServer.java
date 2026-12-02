package wjbench.mctick;

import net.minecraft.server.Services;
import net.minecraft.server.WorldStem;
import net.minecraft.server.packs.repository.PackRepository;
import net.minecraft.world.level.storage.LevelStorageSource;

/*
 * mctick's BenchServer for mcgen: no player joins, so the world loads, the corridor's tickets drive generation, and a
 * server tick is the empty levels' bookkeeping (ticket and unload processing, the entity manager). One difference:
 * a wait for tasks (BlockableEventLoop.managedBlock, which ServerChunkCache.getChunk uses) runs the bench-thread queue
 * first, so a blocking chunk lookup on this thread cannot wait forever on work only this thread would run.
 */
final class GenServer extends BenchServer {
    long waitsDrained;

    GenServer(Thread serverThread, LevelStorageSource.LevelStorageAccess access, PackRepository packs, WorldStem stem,
            Services services, int viewDistance, int simulationDistance) {
        super(serverThread, access, packs, stem, services, viewDistance, simulationDistance);
    }

    @Override
    protected void waitForTasks() {
        int n = GenPool.drain() + Platform.drainBackground();
        if (n > 0) {
            ++waitsDrained;
            return;
        }
        super.waitForTasks();
    }
}
