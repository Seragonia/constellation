#include "sim_test.h"

/* Fails with a division by zero unless every node is there. */
static const char all_rows[] =
    "MATCH (n:N) WITH n ORDER BY n.s RETURN 1 / (CASE WHEN count(n) = 20000 THEN 1 ELSE 0 END)";

/* On a disk whose physical sector is larger than a page, in-memory databases and database files work, and committed
 * rows are there after a crash that keeps or drops each unsynced sector at random. */
CN_TEST(u_api_sim_large_sector)
{
    static const char load[] = "UNWIND range(1, 20000) AS i CREATE (:N {i: i, s: toString(i)})";
    static const char path[] = "D:\\sim.cndb";
    cn_open_options options = sim_options;
    options.temp_dir = "D:\\";
    options.temp_dir_len = 3;
    for (uint32_t file = 0; file < 2; file++) {
        for (uint64_t choice = 0; choice < 4; choice++) {
            struct sim sim = {0};
            os_sim_reset(choice + 1);
            CN_CHECK(os_sim_volume_add('D', &(struct os_sim_volume){.logical_sector = 512, .physical_sector = 16384}) ==
                     CN_OK);
            CN_CHECK(cn_open(file ? path : nullptr, file ? strlen(path) : 0, &options, &sim.db, nullptr) == CN_OK);
            CN_CHECK(cn_connect(sim.db, &sim.conn, nullptr) == CN_OK);
            CN_CHECK(run(sim.conn, load) == CN_OK && run(sim.conn, all_rows) == CN_OK);
            if (file) {
                CN_CHECK(run(sim.conn, "MATCH (n:N) SET n.i = n.i + 1") == CN_OK);
                os_sim_crash(OS_SIM_CRASH_RANDOM, choice);
                (void)cn_disconnect(sim.conn);
                (void)cn_close(sim.db);
                CN_CHECK(cn_open(path, strlen(path), &options, &sim.db, nullptr) == CN_OK);
                CN_CHECK(cn_connect(sim.db, &sim.conn, nullptr) == CN_OK);
                CN_CHECK(run(sim.conn, all_rows) == CN_OK);
            }
            CN_CHECK(whole(&sim));
            CN_CHECK(cn_disconnect(sim.conn) == CN_OK && cn_close(sim.db) == CN_OK);
            if (!file) break;
        }
    }
}
