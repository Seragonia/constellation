#include "sim_test.h"

/* A disk whose physical sector is larger than a page: an in-memory database works on it, and a database file, whose
 * pages a crash could tear, is refused. */
CN_TEST(u_api_sim_large_sector)
{
    os_sim_reset(1);
    CN_CHECK(os_sim_volume_add('D', &(struct os_sim_volume){.logical_sector = 512, .physical_sector = 16384}) == CN_OK);
    cn_open_options options = sim_options;
    options.temp_dir = "D:\\";
    options.temp_dir_len = 3;
    cn_db db;
    cn_conn conn;
    CN_CHECK(cn_open(nullptr, 0, &options, &db, nullptr) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(run(conn, "UNWIND range(1, 20000) AS i CREATE (:N {i: i, s: toString(i)})") == CN_OK);
    CN_CHECK(run(conn, "MATCH (n:N) WITH n ORDER BY n.s RETURN count(n)") == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);

    const char path[] = "D:\\sim.cndb";
    CN_CHECK(cn_open(path, strlen(path), &sim_options, &db, nullptr) == CN_ERR_SECTOR_SIZE);
}
