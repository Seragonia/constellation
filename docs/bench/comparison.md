# Comparison of Constellation, DuckDB and Kuzu

## Results

Constellation completed the synthetic load, 37 reads and 14 writes at each cap. At 1 GiB all 37 reads came within 1.5× of the faster reference. At 32 MiB, 27 of 29 comparable reads met that threshold. The two misses are `distinct_high_card_name` and `join_same_age_pairs`, which take 5 ms and 385 ms when run alone at that cap. `join_triangles` took 2.8 s at 32 MiB, where neither reference completed it. Two queries return different amounts of data to the client at both caps.

At 1 GiB, indexed import took 0.765 s for 1,201,000 rows. A 1,000,000-person load of 12 million rows took 6.0 s, against 4.6 s for Kuzu and 2.9 s for DuckDB. Single-row writes with autocommit took 0.66 to 1.34 ms. The transaction that updated 100,000 rows took 16.4 ms. Deleting 10% of the nodes took 242 ms in a transaction and 382 ms with autocommit.

## Machine and build

| Item | Value |
|---|---|
| CPU | x64 desktop processor, 8 cores, 16 threads |
| RAM | 31 GiB |
| Disk | NVMe SSD, NTFS |
| OS | Windows 11 x64 |
| Constellation | `release` preset (`-O2`, clang 23.1.6), 4 workers |
| DuckDB | v2.0.1, command-line shell |
| Kuzu | 0.11.3, command-line shell |

## Synthetic data

Each person has an `id`, a `name` (`p<id>`), an `age` (18 to 77), `points` (an integer from 0 to 9,999), a `city` (one of 50, skewed toward low numbers), a `score` (a float with three decimals), `active` (a boolean, true for 70%), `joined` (a date between 2015 and 2024) and a `bio` of 30 to 80 characters that starts with one of twelve job words. Each person has 10 `KNOWS` relationships to random persons and one `WORKS_AT` relationship to one of 1,000 companies, with a `since` year.

Each query is written in the language of the engine: openCypher for Constellation and Kuzu, SQL for DuckDB, with recursive CTEs for paths.

## Synthetic method

Windows x64, optimized build, four configured workers. Constellation used its API memory limit, DuckDB 2.0.1 its memory limit and Kuzu 0.11.3 its buffer setting. A Windows Job Object limited the private commit of each process to the tier. Peak working sets include shared and mapped pages and can exceed this cap. The peaks of Constellation's engine for load, reads and writes were 136.19, 88.44 and 168.81 MiB at 1 GiB and 27.56, 29.31 and 27.75 MiB at 32 MiB.

All engines used the same CSV data with 100,000 persons, 1,000 companies, 1,000,000 KNOWS edges and 100,000 WORKS_AT edges. The engines ran one after another. OS file caches stayed warm. Times are milliseconds per execution unless marked otherwise. API queries reuse prepared statements. The times of the reference shells include parsing. One warm-up preceded three measured passes on short cases, or one on long cases. Each reference used the same start prefix as Constellation. Restart is the median of three CLI processes, including open, first primary-key lookup, output and exit.

The ratio divides Constellation's elapsed time by the faster available reference time. FAIL denotes a failed or incomplete run. A dash omits a ratio, and n/a means no equivalent operation. At 32 MiB both reference imports failed. Their subsequent tests used copies of databases loaded at 1 GiB. DuckDB completed 37 and 28 reads at the two limits, Kuzu 36 and 22. Kuzu has no engine-ID comparison here. The checks compare returned row counts and numeric sums, except for the unordered LIMIT where only the row count is defined. The reference shells count the results of `sort_all_rows` and `distinct_high_card_name` while Constellation returns all rows. Independent breadth-first search verified the shortest-path sums of 518 on 100 pairs and 342 on 66 pairs, and the all-shortest counts of 85 on 20 pairs in both runs.

Transaction groups exclude the API commit. A simulation over the CSV files gives 80,069 persons, 621,978 KNOWS edges and 78,869 WORKS_AT edges after all writes. Constellation matched at both caps and DuckDB matched at 1 GiB. Kuzu reported 629,101 KNOWS edges at 1 GiB. At 32 MiB DuckDB reported 101,197 persons, 999,938 KNOWS edges and 99,997 WORKS_AT edges. Kuzu reported 79,069 persons, zero KNOWS edges and 78,869 WORKS_AT edges. Where the counts differ, the write times do not measure the same work.

## 1024 MiB

| Measure | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|
| Load with indexes (s) | 0.765 | 0.381 | 0.6848 | 2.008 |
| Load rows/s including indexes | 1.57e+06 | 3.152e+06 | 1.754e+06 | — |
| File after load (MiB) | 30.3 | 13.76 | 34.9 | — |
| Process peak at load (MiB) | 133.7 | 118.1 | 139.6 | — |
| Read process peak (MiB) | 86.68 | 245.7 | 123.4 | — |
| Restart and indexed lookup (ms) | 36.7 | 41.27 | 37.46 | — |
| Write process peak (MiB) | 167.1 | unmeasured | unmeasured | — |
| Node inserts/s txn | 4754 | 2230 | 4408 | — |
| Node inserts/s auto | 325.2 | 356 | 617.9 | — |
| After writes, standalone KNOWS count | 621978 | 621978 | 629101 | — |
| point_by_engine_id | 0.08875 | 0.2466 | n/a | 0.3599 |
| point_by_id_property | 0.096 | 0.2442 | 0.242 | 0.3967 |
| point_by_name_unindexed | 0.3347 | 1.191 | 4.498 | 0.281 |
| filter_points_1pct | 0.202 | 0.5779 | 0.6 | 0.3495 |
| filter_points_50pct | 0.199 | 0.5889 | 0.85 | 0.3379 |
| filter_city_equal | 0.249 | 0.6101 | 3.66 | 0.4081 |
| filter_bio_prefix | 0.602 | 3.344 | 8.48 | 0.18 |
| filter_active_flag | 0.204 | 0.607 | 0.56 | 0.3643 |
| filter_join_date_range | 0.257 | 0.6709 | 1 | 0.3831 |
| filter_conjunction_of_three | 0.413 | 0.8299 | 3.85 | 0.4977 |
| filter_return_100_rows | 0.165 | 0.6669 | 0.62 | 0.2661 |
| agg_count_all | 0.068 | 0.3769 | 0.38 | 0.1804 |
| agg_int_sum_avg_min_max | 0.252 | 0.7272 | 2.86 | 0.3465 |
| agg_float_sum_avg_min_max | 0.26 | 0.7899 | 1.37 | 0.3292 |
| agg_count_distinct_city | 0.373 | 0.711 | 5.21 | 0.5246 |
| agg_group_city | 0.618 | 1.197 | 5.86 | 0.5163 |
| agg_group_age_city | 4.122 | 4.263 | 5.75 | 0.9669 |
| agg_group_having | 0.632 | 1.194 | 5.86 | 0.5293 |
| agg_global_filtered | 0.472 | 0.8581 | 1.72 | 0.5501 |
| sort_top10_int | 0.366 | 0.9029 | 1.06 | 0.4054 |
| sort_top10_string | 0.407 | 2.018 | 5.15 | 0.2017 |
| sort_top100_two_keys | 0.803 | 1.113 | 0.97 | 0.8278 |
| sort_all_rows | 2.54 | 3.162 | 29.46 | 0.8033 |
| distinct_low_card_city | 0.361 | 0.7532 | 10.92 | 0.4793 |
| distinct_high_card_name | 4.825 | 3.723 | 20.2 | 1.296 |
| join_works_at_company_filter | 0.363 | 0.8831 | 0.7 | 0.5186 |
| join_same_city_neighbour | 0.452 | 8.829 | 52.76 | 0.05119 |
| join_friends_of_friends_all | 0.277 | 29.12 | 10.3 | 0.02689 |
| join_triangles | 54.62 | 71.3 | 1801 | 0.7661 |
| optional_knows_active | 0.503 | 3.416 | 30.93 | 0.1472 |
| join_same_age_pairs | 384.7 | 423.4 | 1.46e+04 | 0.9087 |
| hop1_count | 0.1016 | 0.2813 | 0.849 | 0.3614 |
| hop2_count_distinct | 0.2282 | 0.8071 | 3.57 | 0.2827 |
| var_length_1_3 | 2.585 | 17.72 | 2.142 | 1.207 |
| var_length_1_3_filter_nodes | 0.8873 | 20.77 | 59.39 | 0.04272 |
| shortest_path | 1.192 | 222.8 | 12.47 | 0.09561 |
| all_shortest_paths | 1.204 | 274.1 | 21.27 | 0.05659 |
| write_create_node_txn | 0.2948 | 0.4484 | 0.2268 | 1.3 |
| write_create_node_auto | 0.8205 | 2.809 | 1.618 | 0.5071 |
| write_create_rel_txn | 0.2086 | 0.7178 | 0.4827 | 0.4322 |
| write_create_rel_auto | 0.7155 | 2.74 | 10.76 | 0.2611 |
| write_update_node_txn | 0.1799 | 0.4599 | 0.3355 | 0.5362 |
| write_update_node_auto | 0.6585 | 2.572 | 6.718 | 0.256 |
| write_delete_rel_txn | 0.205 | 0.4438 | 1.133 | 0.4619 |
| write_delete_rel_auto | 1.337 | 1.776 | 2.671 | 0.7528 |
| write_delete_node_txn | 0.5184 | 2.157 | 0.6002 | 0.8637 |
| write_delete_node_auto | 1.186 | 12.09 | 3.018 | 0.393 |
| write_bulk_update_txn | 16.43 | 7.189 | 98.95 | 2.285 |
| write_bulk_update_auto | 44.24 | 6.884 | 103.7 | 6.426 |
| write_bulk_delete_10pct_txn | 242.3 | 313.8 | 1654 | 0.7721 |
| write_bulk_delete_10pct_auto | 381.7 | 149.3 | 1564 | 2.557 |

## 32 MiB

| Measure | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|
| Load with indexes (s) | 6.969 | FAIL | FAIL | — |
| Load rows/s including indexes | 1.723e+05 | FAIL | FAIL | — |
| File after load (MiB) | 30.3 | FAIL | FAIL | — |
| Process peak at load (MiB) | 24.83 | 48.45 | 36.39 | — |
| Read process peak (MiB) | 27.44 | 48.43 | 40.04 | — |
| Restart and indexed lookup (ms) | 27.46 | 42.04 | 45.18 | — |
| Write process peak (MiB) | 25.78 | unmeasured | unmeasured | — |
| Node inserts/s txn | 4516 | 2491 | FAIL | — |
| Node inserts/s auto | 120.5 | 170.3 | 264.4 | — |
| After writes, standalone KNOWS count | 621978 | 999938 | 0 | — |
| point_by_engine_id | 0.08351 | 0.2618 | n/a | 0.319 |
| point_by_id_property | 0.09275 | 0.2607 | 0.247 | 0.3755 |
| point_by_name_unindexed | 0.3317 | 1.283 | 4.618 | 0.2585 |
| filter_points_1pct | 0.205 | 0.6049 | 0.54 | 0.3796 |
| filter_points_50pct | 0.172 | 0.613 | 0.84 | 0.2806 |
| filter_city_equal | 0.288 | 0.6032 | FAIL | 0.4775 |
| filter_bio_prefix | 0.713 | 3.456 | 8.74 | 0.2063 |
| filter_active_flag | 0.222 | 0.5839 | 0.57 | 0.3895 |
| filter_join_date_range | 0.289 | 0.6871 | 1 | 0.4206 |
| filter_conjunction_of_three | 0.456 | 0.803 | 3.78 | 0.5679 |
| filter_return_100_rows | 0.153 | 0.809 | 0.69 | 0.2217 |
| agg_count_all | 0.088 | 0.459 | 0.47 | 0.1917 |
| agg_int_sum_avg_min_max | 0.247 | 0.8001 | 2.83 | 0.3087 |
| agg_float_sum_avg_min_max | 0.275 | 0.809 | FAIL | 0.3399 |
| agg_count_distinct_city | 0.34 | 0.8061 | FAIL | 0.4218 |
| agg_group_city | 0.875 | 1.191 | 5.79 | 0.7347 |
| agg_group_age_city | 4.424 | 4.34 | 5.37 | 1.019 |
| agg_group_having | 0.945 | 1.303 | 6.14 | 0.7252 |
| agg_global_filtered | 0.416 | 0.9089 | 1.82 | 0.4577 |
| sort_top10_int | 0.366 | 1.006 | 0.99 | 0.3697 |
| sort_top10_string | 0.396 | 2.284 | 6.11 | 0.1734 |
| sort_top100_two_keys | 0.803 | 1.178 | 0.99 | 0.8111 |
| sort_all_rows | 2.519 | 3.236 | FAIL | 0.7784 |
| distinct_low_card_city | 0.388 | 0.874 | 8.24 | 0.4439 |
| distinct_high_card_name | 220.5 | 3.709 | FAIL | 59.46 |
| join_works_at_company_filter | 0.373 | 0.8869 | 0.63 | 0.5921 |
| join_same_city_neighbour | 0.478 | FAIL | FAIL | — |
| join_friends_of_friends_all | 10.94 | FAIL | 10.28 | 1.064 |
| join_triangles | 2844 | FAIL | FAIL | — |  |
| optional_knows_active | 0.595 | FAIL | FAIL | — |
| join_same_age_pairs | 2499 | 435 | 1.528e+04 | 5.746 |
| hop1_count | 0.1096 | 0.3225 | FAIL | 0.3399 |
| hop2_count_distinct | 0.1877 | FAIL | FAIL | — |
| var_length_1_3 | 2.452 | FAIL | FAIL | — |
| var_length_1_3_filter_nodes | 0.8559 | FAIL | FAIL | — |
| shortest_path | 1.302 | FAIL | FAIL | — |
| all_shortest_paths | 1.228 | FAIL | FAIL | — |
| write_create_node_txn | 0.2995 | 0.4014 | FAIL | 0.7461 |
| write_create_node_auto | 0.412 | 5.871 | 3.781 | 0.109 |
| write_create_rel_txn | 0.2074 | 0.6105 | FAIL | 0.3397 |
| write_create_rel_auto | 0.403 | 5.035 | FAIL | 0.08004 |
| write_update_node_txn | 0.189 | 0.3754 | 0.3295 | 0.5736 |
| write_update_node_auto | 0.4755 | 4.765 | 4.04 | 0.1177 |
| write_delete_rel_txn | 0.2163 | 0.4739 | FAIL | 0.4564 |
| write_delete_rel_auto | 1.055 | 5.112 | 7.462 | 0.2064 |
| write_delete_node_txn | 0.5332 | FAIL | 0.3295 | 1.618 |
| write_delete_node_auto | 5.311 | FAIL | 4.179 | 1.271 |
| write_bulk_update_txn | 796.5 | 5.137 | FAIL | 155.1 |
| write_bulk_update_auto | 1007 | 8.996 | FAIL | 111.9 |
| write_bulk_delete_10pct_txn | 952.6 | FAIL | 128.3 | 7.425 |
| write_bulk_delete_10pct_auto | 682.9 | FAIL | 142.4 | 4.796 |

## Remaining costs

### Writes

An autocommit writes its log blocks through a separate write-through handle into space the log has already reserved, so a commit waits for one device write and no file flush. Bulk updates and deletes rebuild the affected trees in the statement. At 32 MiB the rebuilt trees do not fit in memory, and the bulk rows take 0.7 to 1 s.

### Import

At 1,000,000 persons, building the relationship indexes took 1.28 s and parsing the node file took 1.16 s.

### Strings and sorting

Dictionary codes are local to a block, so grouping or comparing strings across blocks needs the values themselves. `sort_all_rows` and `distinct_high_card_name` deliver 100,000 rows to the client in Constellation, while the reference shells count the result.

### Joins and scans

Building and checking the adjacency sets took 18.1% of the samples of friends of friends, 29.3% of optional active neighbours and 23.5% of same-city neighbours. Scans align separate node and property streams.

## Data set method

The tables of LDBC SNB BI SF1, its Person subset and Graph500-22 were measured with an earlier build than the synthetic tables.

Times include opening a fresh CLI process, executing one query, writing the answer and exiting. Queries are in milliseconds. Failed loads at 32 MiB are followed by a separate attempt to open the corresponding 1 GiB database under the 32 MiB cap. A dash means no valid comparison or no complete database. A failed process or a reported error is a failure even if it created a partial file. All successful answers were checked against the result column.

For full SF1 and Graph500, both caps opened the databases loaded at 1 GiB, and each engine also attempted the 32 MiB imports. Each process ran under the same Windows private commit limit as the synthetic tests. DuckDB used a buffer target of at most 512 MiB. Kuzu used at most 384 MiB with four workers, except for full SF1, where it used one worker and at most 512 MiB.

## LDBC SNB BI SF1

The data set has 31 tables with 2,997,352 nodes and 17,196,776 relationships. Preparation outside the timer concatenated gzip parts, removed repeated headers and placed identifiers first in standard CSV. Dates compare as ISO text. The queries are not those of the official BI workload, and the update streams are left out.

### 1024 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 306.3 | 7.029 | 44.5 | 43.57 |
| Database (MiB) |  | 666.7 | 539 | 1750 | — |
| Persons | 10,295 | 28.67 | 49.92 | 96.55 | 0.5743 |
| Pre-2012 posts and total length | 553,416 / 14,024,864 | 972.8 | 65.56 | 218.5 | 14.84 |
| Comments ≥40 and total length | 581,136 / 53,128,691 | 215.9 | 47.12 | 106.7 | 4.583 |
| KNOWS edges | 173,014 | 1192 | 47.03 | 96.49 | 25.34 |
| Directed two-hop paths | 7,622,269 | 1208 | 77.55 | 91.5 | 15.57 |
| Transitive triangles | 295,684 | 6484 | 131.2 | 210.4 | 49.43 |
| Same-gender neighbours | 86,278 | 1247 | 54.86 | 85.6 | 22.72 |
| Comments replying to posts | 950,418 | 1376 | 49.62 | 133.6 | 27.73 |

### 32 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 509.4 | FAIL | FAIL | — |
| Database (MiB) |  | 666.7 | — | — | — |
| Persons | 10,295 | 26.34 | 50.15 | FAIL | 0.5253 |
| Pre-2012 posts and total length | 553,416 / 14,024,864 | 1004 | FAIL | FAIL | — |
| Comments ≥40 and total length | 581,136 / 53,128,691 | 299.3 | 48.21 | FAIL | 6.209 |
| KNOWS edges | 173,014 | 1325 | 45.07 | FAIL | 29.39 |
| Directed two-hop paths | 7,622,269 | 1374 | FAIL | FAIL | — |
| Transitive triangles | 295,684 | 8260 | FAIL | FAIL | — |
| Same-gender neighbours | 86,278 | 1306 | FAIL | FAIL | — |
| Comments replying to posts | 950,418 | 5544 | 44.83 | FAIL | 123.7 |

## SF1 Person and Person_knows_Person

Both tables are complete, with 10,295 people and 173,014 directed edges.

### 1024 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 1.369 | 0.1799 | 0.4191 | 7.612 |
| Database (MiB) |  | 18.67 | 5.262 | 25.68 | — |
| Persons | 10,295 | 27.09 | 42.01 | 31.18 | 0.869 |
| KNOWS edges | 173,014 | 53.63 | 44.48 | 36.04 | 1.488 |
| Directed two-hop paths | 7,622,269 | 71.16 | 66.39 | 31.33 | 2.271 |
| Transitive triangles | 295,684 | 2823 | 115.3 | 161.1 | 24.49 |
| Same-gender neighbours | 86,278 | 62.43 | 45.05 | 46.55 | 1.386 |

### 32 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 1.513 | FAIL | FAIL | — |
| Database (MiB) |  | 18.67 | — | — | — |
| Persons | 10,295 | 25.39 | 46.17 | 47.25 | 0.55 |
| KNOWS edges | 173,014 | 51.26 | 41.98 | 31.45 | 1.63 |
| Directed two-hop paths | 7,622,269 | 136.8 | FAIL | FAIL | — |
| Transitive triangles | 295,684 | 2788 | FAIL | 162.9 | 17.12 |
| Same-gender neighbours | 86,278 | 59.76 | 44.65 | 42.14 | 1.418 |

## Graph500-22

The input is the original Parquet files with 2,396,657 vertices and 64,155,735 directed edges. Connectivity ignores direction. DuckDB loaded two tables without adjacency indexes. For distance, DuckDB scanned the edge table against the frontier, with join order and build-side selection fixed to avoid a 1 GiB hash allocation.

### 1024 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 268.4 | 0.8884 | FAIL | 302.1 |
| Database (MiB) |  | 523.1 | 175.3 | — | — |
| Two hops from 0 | 10,976 | 1830 | 105.1 | — | 17.42 |
| Distance from 0 to 4,194,303 | 3 | 2130 | 483.5 | — | 4.406 |
| Weak components | 734 | 4.689e+04 | 2.669e+04 | — | 1.757 |

### 32 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 254.5 | FAIL | FAIL | — |
| Database (MiB) |  | 523.1 | — | — | — |
| Two hops from 0 | 10,976 | 1827 | FAIL | — | — |
| Distance from 0 to 4,194,303 | 3 | 2365 | FAIL | — | — |
| Weak components | 734 | 4.41e+04 | FAIL | — | — |

## Costs of the data sets

### SF1

The loader stages and sorts several copies of the keys, properties and relationship orders. Scan took 934 ms for posts, where it compares variable-length ISO strings, and 180 ms for comments.

The full graph has 17.2 million relationships, of which 173,014 are `KNOWS`. Finding them took most of the time of the two-hop, edge-count and same-gender queries: the first Expand of the two-hop query took 1,144 ms at 1 GiB, and the next one 10 ms. At 32 MiB the replies took 5.54 s, including 2.98 s of I/O wait in Expand.

For triangles, the intersection took 1.99 s, and two ExpandInto operators took another 2.61 s to match the relationship identities.

### Graph500

DuckDB stored two columns of edges and built no adjacency. Constellation resolved 128 million endpoints, sorted the adjacency streams and built both directions and the type tree. The 32 MiB import used about 4.6 GiB of temporary file space. Kuzu exhausted its buffer pool at 1 GiB. Neither reference imported the graph at 32 MiB.

Two hops spent 514 ms scanning 2,396,657 vertices for the start and 1,053 ms expanding, including 865 ms waiting for I/O. Distance used 528 ms in its first scan and 1,451 ms in PathSearch, including 1,132 ms waiting for I/O. No index was declared on the external id. Weak components spent 47.0 s in the algorithm, with 182 ms of I/O wait.

## Unsupported statements

Kuzu has no equivalent of `point_by_engine_id`: the offset of a node does not follow the load order.

## How to reproduce

Run from the root of the repository, with the DuckDB and Kuzu shells in `engines\`:

```
build.cmd release

out\release\src\api\bench_api.exe run\cn.cndb 100000 1024 --csv run\csv --threads 4 --writes

python -I tests\bench\compare.py duckdb engines\duckdb\duckdb.exe run\csv run\d.db 100000 load
python -I tests\bench\compare.py duckdb engines\duckdb\duckdb.exe run\csv run\d.db 100000 reads
python -I tests\bench\compare.py duckdb engines\duckdb\duckdb.exe run\csv run\d.db 100000 writes
python -I tests\bench\compare.py kuzu engines\kuzu\kuzu.exe run\csv run\k.kz 100000 load
python -I tests\bench\compare.py kuzu engines\kuzu\kuzu.exe run\csv run\k.kz 100000 reads
python -I tests\bench\compare.py kuzu engines\kuzu\kuzu.exe run\csv run\k.kz 100000 writes
```
