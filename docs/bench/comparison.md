# Comparison of Constellation, DuckDB and Kuzu

## Results

Constellation completed the synthetic load, 37 reads and 14 writes at each limit. At 1 GiB all 37 reads came within 1.5× of the faster reference, and 35 were faster than both. At 32 MiB, 27 of the 29 reads that a reference completed came within 1.5×. The two misses are `distinct_high_card_name` and `join_same_age_pairs`. `join_triangles` took 2.2 s at 32 MiB, where neither reference completed it.

The largest gap in the synthetic tables is bulk updates. Updating 100,000 rows in a transaction took 16.3 ms at 1 GiB, against 5.0 ms for DuckDB, and 171 ms at 32 MiB, against 3.1 ms.

At 1 GiB, indexed import took 0.488 s for 1,201,000 rows. LDBC SNB BI SF1 took 65 s to load, against 6.2 s for DuckDB and 37.5 s for Kuzu, and Graph500-22 took 104 s, against 1.2 s for DuckDB, which builds no adjacency. Only Constellation imported either at 32 MiB. On the full SF1 graph DuckDB answered seven of the eight queries faster at 1 GiB, by 1.2× to 8.2×. On Graph500 Constellation was 3.0× faster on the distance and 5.1× faster on the weak components.

With a memory limit of 100 MiB, Constellation loaded and queried a graph of 100 million nodes and 900 million relationships.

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

Windows x64, optimized build, four configured workers. Constellation used its API memory limit, DuckDB 2.0.1 its memory limit and Kuzu 0.11.3 its buffer setting. A Windows Job Object limited the private commit of each process to the tier. Peak working sets include shared and mapped pages and can exceed this cap. The peaks of Constellation's engine for load, reads and writes were 90.75, 138.06 and 102.63 MiB at 1 GiB and 27.50, 29.75 and 29.56 MiB at 32 MiB.

All engines used the same CSV data with 100,000 persons, 1,000 companies, 1,000,000 KNOWS edges and 100,000 WORKS_AT edges. The engines ran one after another. OS file caches stayed warm. Times are milliseconds per execution unless marked otherwise. API queries reuse prepared statements. The times of the reference shells include parsing. One warm-up preceded three measured passes on short cases, or one on long cases. Each reference used the same start prefix as Constellation. Restart is the median of three CLI processes, including open, first primary-key lookup, output and exit.

The ratio divides Constellation's elapsed time by the faster available reference time. FAIL denotes a failed or incomplete run. A dash omits a ratio, and n/a means no equivalent operation. At 32 MiB both reference imports failed. Their subsequent tests used copies of databases loaded at 1 GiB. DuckDB completed 37 and 28 reads at the two limits, Kuzu 36 and 21. Kuzu has no engine-ID comparison here. The checks compare returned row counts and numeric sums, except for the unordered LIMIT where only the row count is defined. The reference shells count the results of `sort_all_rows` and `distinct_high_card_name` while Constellation returns all rows, so the tables give no ratio for them. Independent breadth-first search verified the shortest-path sum of 518 on 100 pairs and the all-shortest count of 85 on 20 pairs in both runs.

Transaction groups exclude the API commit. A simulation over the CSV files gives 80,069 persons, 621,978 KNOWS edges and 78,869 WORKS_AT edges after all writes. Constellation matched at both caps and DuckDB matched at 1 GiB. Kuzu reported 629,093 KNOWS edges at 1 GiB. At 32 MiB DuckDB reported 101,197 persons, 999,938 KNOWS edges and 89,930 WORKS_AT edges, and Kuzu did not complete the writes. Where the counts differ, the write times do not measure the same work.

## 1024 MiB

| Measure | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|
| Load with indexes (s) | 0.4882 | 0.346 | 0.5291 | 1.411 |
| Load rows/s including indexes | 2.46e+06 | 3.471e+06 | 2.27e+06 | — |
| File after load (MiB) | 36.19 | 13.76 | 34.9 | — |
| Process peak at load (MiB) | 87.26 | 118.7 | 123.2 | — |
| Read process peak (MiB) | 135.5 | 246.9 | 122.2 | — |
| Restart and indexed lookup (ms) | 24.73 | 42.07 | 36.86 | — |
| Write process peak (MiB) | 100 | unmeasured | unmeasured | — |
| Node inserts/s txn | 4924 | 2778 | 3635 | — |
| Node inserts/s auto | 668.4 | 554.3 | 579.7 | — |
| After writes, standalone KNOWS count | 621978 | 621978 | 629093 | — |
| point_by_engine_id | 0.1049 | 0.2442 | n/a | 0.4295 |
| point_by_id_property | 0.1034 | 0.2571 | 0.2605 | 0.4023 |
| point_by_name_unindexed | 0.3755 | 1.284 | 4.699 | 0.2924 |
| filter_points_1pct | 0.243 | 0.5829 | 0.52 | 0.4673 |
| filter_points_50pct | 0.196 | 0.6189 | 0.87 | 0.3167 |
| filter_city_equal | 0.267 | 0.608 | 3.67 | 0.4392 |
| filter_bio_prefix | 0.718 | 3.342 | 8.27 | 0.2148 |
| filter_active_flag | 0.236 | 0.6001 | 0.52 | 0.4538 |
| filter_join_date_range | 0.246 | 0.6549 | 1.05 | 0.3756 |
| filter_conjunction_of_three | 0.48 | 0.8061 | 3.71 | 0.5955 |
| filter_return_100_rows | 0.182 | 0.6731 | 0.61 | 0.2984 |
| agg_count_all | 0.092 | 0.3841 | 0.4 | 0.2395 |
| agg_int_sum_avg_min_max | 0.237 | 0.757 | 2.76 | 0.3131 |
| agg_float_sum_avg_min_max | 0.32 | 0.7839 | 1.22 | 0.4082 |
| agg_count_distinct_city | 0.407 | 0.736 | 4.34 | 0.553 |
| agg_group_city | 0.693 | 1.226 | 6.3 | 0.5653 |
| agg_group_age_city | 4.456 | 4.185 | 5.19 | 1.065 |
| agg_group_having | 0.654 | 1.284 | 5.93 | 0.5093 |
| agg_global_filtered | 0.443 | 0.8719 | 1.72 | 0.5081 |
| sort_top10_int | 0.395 | 0.87 | 0.91 | 0.454 |
| sort_top10_string | 0.466 | 2.153 | 4.9 | 0.2165 |
| sort_top100_two_keys | 0.803 | 1.155 | 1.02 | 0.7873 |
| sort_all_rows | 2.566 | 3.229 | 27.39 | — |
| distinct_low_card_city | 0.66 | 0.7482 | 8.18 | 0.8822 |
| distinct_high_card_name | 4.914 | 3.888 | 14.59 | — |
| join_works_at_company_filter | 0.54 | 0.8721 | 0.67 | 0.806 |
| join_same_city_neighbour | 0.496 | 9.017 | 51.31 | 0.05501 |
| join_friends_of_friends_all | 0.336 | 30.46 | 10 | 0.0336 |
| join_triangles | 53.44 | 72.14 | 1420 | 0.7407 |
| optional_knows_active | 0.544 | 3.525 | 31.32 | 0.1543 |
| join_same_age_pairs | 395.1 | 414.8 | 1.044e+04 | 0.9527 |
| hop1_count | 0.1344 | 0.2819 | 0.7688 | 0.4768 |
| hop2_count_distinct | 0.2207 | 0.7919 | 3.225 | 0.2786 |
| var_length_1_3 | 2.019 | 17.76 | 2.176 | 0.9277 |
| var_length_1_3_filter_nodes | 0.7484 | 22.89 | 45.9 | 0.03269 |
| shortest_path | 1.009 | 188.7 | 12.29 | 0.08212 |
| all_shortest_paths | 1.012 | 200.7 | 28.92 | 0.035 |
| write_create_node_txn | 0.2031 | 0.36 | 0.2751 | 0.7382 |
| write_create_node_auto | 1.496 | 1.804 | 1.725 | 0.8673 |
| write_create_rel_txn | 0.1272 | 0.5613 | 0.5828 | 0.2266 |
| write_create_rel_auto | 1.515 | 1.738 | 1.859 | 0.8716 |
| write_update_node_txn | 0.1278 | 0.3606 | 0.3638 | 0.3546 |
| write_update_node_auto | 1.673 | 1.595 | 1.638 | 1.049 |
| write_delete_rel_txn | 0.1254 | 0.4558 | 1.084 | 0.2751 |
| write_delete_rel_auto | 1.459 | 1.834 | 2.484 | 0.7956 |
| write_delete_node_txn | 0.4887 | 2.12 | 0.5173 | 0.9447 |
| write_delete_node_auto | 1.83 | 5.756 | 1.918 | 0.9541 |
| write_bulk_update_txn | 16.28 | 5.008 | 94.49 | 3.251 |
| write_bulk_update_auto | 19.76 | 4.889 | 105 | 4.04 |
| write_bulk_delete_10pct_txn | 155.4 | 304.7 | 1293 | 0.5099 |
| write_bulk_delete_10pct_auto | 137.1 | 133.2 | 1226 | 1.029 |

## 32 MiB

| Measure | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|
| Load with indexes (s) | 2.092 | FAIL | FAIL | — |
| Load rows/s including indexes | 5.742e+05 | FAIL | FAIL | — |
| File after load (MiB) | 34.3 | FAIL | FAIL | — |
| Process peak at load (MiB) | 23.89 | 48.16 | 35.74 | — |
| Read process peak (MiB) | 27 | 48.05 | 40.13 | — |
| Restart and indexed lookup (ms) | 21.72 | 39.63 | FAIL | — |
| Write process peak (MiB) | 26.77 | unmeasured | unmeasured | — |
| Node inserts/s txn | 4864 | 2496 | FAIL | — |
| Node inserts/s auto | 618.7 | 550.4 | 678.1 | — |
| After writes, standalone KNOWS count | 621978 | 999938 | FAIL | — |
| point_by_engine_id | 0.1075 | 0.3109 | n/a | 0.3457 |
| point_by_id_property | 0.1133 | 0.2365 | 0.253 | 0.479 |
| point_by_name_unindexed | 0.3833 | 1.183 | FAIL | 0.3239 |
| filter_points_1pct | 0.238 | 0.5898 | 0.47 | 0.5064 |
| filter_points_50pct | 0.242 | 0.5951 | 0.78 | 0.4067 |
| filter_city_equal | 0.289 | 0.6008 | 3.83 | 0.481 |
| filter_bio_prefix | 0.694 | 3.367 | 8.36 | 0.2061 |
| filter_active_flag | 0.22 | 0.6139 | 0.52 | 0.4231 |
| filter_join_date_range | 0.26 | 1.033 | 1.02 | 0.2549 |
| filter_conjunction_of_three | 0.49 | 0.85 | 3.68 | 0.5765 |
| filter_return_100_rows | 0.176 | 0.7961 | FAIL | 0.2211 |
| agg_count_all | 0.142 | 0.3879 | 0.4 | 0.3661 |
| agg_int_sum_avg_min_max | 0.247 | 0.7491 | 2.87 | 0.3297 |
| agg_float_sum_avg_min_max | 0.282 | 0.7901 | 1.26 | 0.3569 |
| agg_count_distinct_city | 0.566 | 0.7639 | 4.84 | 0.7409 |
| agg_group_city | 0.941 | 1.313 | 5.82 | 0.7167 |
| agg_group_age_city | 4.694 | 4.083 | 5.32 | 1.15 |
| agg_group_having | 0.98 | 1.308 | FAIL | 0.7491 |
| agg_global_filtered | 0.535 | 0.901 | 1.87 | 0.5938 |
| sort_top10_int | 0.521 | 0.8531 | 1.18 | 0.6107 |
| sort_top10_string | 0.665 | 2.126 | 5.05 | 0.3128 |
| sort_top100_two_keys | 0.861 | 1.199 | FAIL | 0.7181 |
| sort_all_rows | 2.576 | 3.167 | FAIL | — |
| distinct_low_card_city | 0.388 | 0.756 | 8.07 | 0.5132 |
| distinct_high_card_name | 129.4 | 4.04 | FAIL | — |
| join_works_at_company_filter | 0.569 | 1.279 | 0.67 | 0.8493 |
| join_same_city_neighbour | 0.497 | FAIL | FAIL | — |
| join_friends_of_friends_all | 11.18 | FAIL | 12.2 | 0.9162 |
| join_triangles | 2231 | FAIL | FAIL | — |
| optional_knows_active | 0.607 | FAIL | FAIL | — |
| join_same_age_pairs | 2438 | 438.1 | 1.043e+04 | 5.565 |
| hop1_count | 0.1267 | 0.2907 | FAIL | 0.4359 |
| hop2_count_distinct | 0.2263 | FAIL | FAIL | — |
| var_length_1_3 | 2.92 | FAIL | FAIL | — |
| var_length_1_3_filter_nodes | 1.446 | FAIL | FAIL | — |
| shortest_path | 1.169 | FAIL | FAIL | — |
| all_shortest_paths | 1.053 | FAIL | FAIL | — |
| write_create_node_txn | 0.2056 | 0.4007 | FAIL | 0.5131 |
| write_create_node_auto | 1.616 | 1.817 | 1.475 | 1.096 |
| write_create_rel_txn | 0.1363 | 0.5346 | FAIL | 0.255 |
| write_create_rel_auto | 1.472 | 1.89 | FAIL | 0.779 |
| write_update_node_txn | 0.1093 | 0.3427 | FAIL | 0.3188 |
| write_update_node_auto | 1.349 | 1.48 | FAIL | 0.9117 |
| write_delete_rel_txn | 0.1306 | 0.4346 | FAIL | 0.3005 |
| write_delete_rel_auto | 1.861 | 1.705 | FAIL | 1.091 |
| write_delete_node_txn | 0.5164 | FAIL | FAIL | — |
| write_delete_node_auto | 7.09 | FAIL | FAIL | — |
| write_bulk_update_txn | 170.7 | 3.111 | FAIL | 54.87 |
| write_bulk_update_auto | 216.8 | 5.512 | FAIL | 39.33 |
| write_bulk_delete_10pct_txn | 455.9 | FAIL | FAIL | — |
| write_bulk_delete_10pct_auto | 345 | FAIL | FAIL | — |

## Remaining costs

### Writes

A commit writes its log blocks into space the log has already reserved and then flushes the file once, so a single-row autocommit takes about as long as one flush of the disk. Bulk updates and deletes rebuild the affected trees in the statement. At 32 MiB the rebuilt trees do not fit in memory, and the bulk rows take 0.17 to 0.46 s.

### Strings and sorting

Dictionary codes are local to a block, so grouping or comparing strings across blocks needs the values themselves. `sort_all_rows` and `distinct_high_card_name` deliver 100,000 rows to the client in Constellation, while the reference shells count the result.

## Data set method

Times include opening a fresh CLI process, executing one query, writing the answer and exiting. Queries are in milliseconds and ran once. Failed loads at 32 MiB are followed by a separate attempt to open the corresponding 1 GiB database under the 32 MiB cap. A dash means no valid comparison or no complete database. A failed process or a reported error is a failure even if it created a partial file. All successful answers were checked against the result column.

Each process ran under the same Windows private commit limit as the synthetic tests. DuckDB used a buffer target of at most 512 MiB. Kuzu used at most 512 MiB with one worker for the two SF1 data sets, and at most 384 MiB with four workers for Graph500.

## LDBC SNB BI SF1

The data set has 31 tables with 2,997,352 nodes and 17,196,776 relationships. Preparation outside the timer concatenated gzip parts, removed repeated headers and placed identifiers first in standard CSV. Dates compare as ISO text. The queries are not those of the official BI workload, and the update streams are left out.

### 1024 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 64.97 | 6.228 | 37.48 | 10.43 |
| Database (MiB) |  | 666.7 | 540.5 | 1750 | — |
| Persons | 10,295 | 27.69 | 44.15 | 71.78 | 0.6272 |
| Pre-2012 posts and total length | 553,416 / 14,024,864 | 337.8 | 60.21 | 178.5 | 5.611 |
| Comments ≥40 and total length | 581,136 / 53,128,691 | 52.78 | 43.96 | 91.16 | 1.201 |
| KNOWS edges | 173,014 | 181.3 | 43.03 | 70.11 | 4.213 |
| Directed two-hop paths | 7,622,269 | 185 | 71.38 | 73.55 | 2.591 |
| Transitive triangles | 295,684 | 1011 | 123.6 | 218.5 | 8.181 |
| Same-gender neighbours | 86,278 | 194.7 | 47.67 | 80.37 | 4.085 |
| Comments replying to posts | 950,418 | 182.5 | 39.86 | 113.7 | 4.578 |

### 32 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 351.5 | FAIL | FAIL | — |
| Database (MiB) |  | 666.7 | — | — | — |
| Persons | 10,295 | 23.67 | 44.51 | FAIL | 0.5319 |
| Pre-2012 posts and total length | 553,416 / 14,024,864 | 580.1 | FAIL | FAIL | — |
| Comments ≥40 and total length | 581,136 / 53,128,691 | 48.97 | 43.73 | FAIL | 1.12 |
| KNOWS edges | 173,014 | 182.4 | 41.25 | FAIL | 4.421 |
| Directed two-hop paths | 7,622,269 | 191.7 | FAIL | FAIL | — |
| Transitive triangles | 295,684 | 3450 | FAIL | FAIL | — |
| Same-gender neighbours | 86,278 | 192.7 | FAIL | FAIL | — |
| Comments replying to posts | 950,418 | 77.74 | 41.38 | FAIL | 1.879 |

## SF1 Person and Person_knows_Person

Both tables are complete, with 10,295 people and 173,014 directed edges.

### 1024 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 0.3249 | 0.1942 | 0.4452 | 1.673 |
| Database (MiB) |  | 19.83 | 5.262 | 25.68 | — |
| Persons | 10,295 | 34.15 | 44.98 | 48.68 | 0.7593 |
| KNOWS edges | 173,014 | 37.14 | 39.25 | 40.03 | 0.9463 |
| Directed two-hop paths | 7,622,269 | 38.08 | 64.95 | 39.11 | 0.9737 |
| Transitive triangles | 295,684 | 240.3 | 116.6 | 165.7 | 2.061 |
| Same-gender neighbours | 86,278 | 42.47 | 47.82 | 53.76 | 0.8882 |

### 32 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 0.4417 | FAIL | FAIL | — |
| Database (MiB) |  | 18.67 | — | — | — |
| Persons | 10,295 | 26.92 | 44.6 | 34.62 | 0.7776 |
| KNOWS edges | 173,014 | 34.89 | 39.76 | 32.31 | 1.08 |
| Directed two-hop paths | 7,622,269 | 33.05 | FAIL | 32.23 | 1.025 |
| Transitive triangles | 295,684 | 265.5 | FAIL | 161.9 | 1.639 |
| Same-gender neighbours | 86,278 | 82.21 | 44.76 | 41.2 | 1.996 |

## Graph500-22

The input is the original Parquet files with 2,396,657 vertices and 64,155,735 directed edges. Connectivity ignores direction. DuckDB loaded two tables without adjacency indexes. For distance, DuckDB scanned the edge table against the frontier, with join order and build-side selection fixed to avoid a 1 GiB hash allocation.

### 1024 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 103.8 | 1.185 | FAIL | 87.56 |
| Database (MiB) |  | 523.1 | 175.3 | — | — |
| Two hops from 0 | 10,976 | 80.57 | 66.67 | — | 1.208 |
| Distance from 0 to 4,194,303 | 3 | 207.1 | 621.9 | — | 0.333 |
| Weak components | 734 | 4822 | 2.473e+04 | — | 0.195 |

### 32 MiB

| Measure | Result | Constellation | DuckDB | Kuzu | C / fastest reference |
|---|---:|---:|---:|---:|---:|
| Load (s) |  | 151.4 | FAIL | FAIL | — |
| Database (MiB) |  | 523.1 | — | — | — |
| Two hops from 0 | 10,976 | 63.12 | FAIL | — | — |
| Distance from 0 to 4,194,303 | 3 | 163.5 | FAIL | — | — |
| Weak components | 734 | 3509 | FAIL | — | — |

DuckDB stored two columns of edges and built no adjacency. Constellation resolved 128 million endpoints, sorted the adjacency streams and built both directions and the type tree. Kuzu exhausted its buffer pool at 1 GiB. Neither reference imported the graph at 32 MiB.

## 100 million nodes and 900 million relationships

Constellation alone, with a memory limit of 100 MiB. Measured with an earlier build than the other tables, on a machine that ran other work at the same time. Query times leave out the start of the process. The answers matched values computed from the formulas of the generator.

| Measure | Time | Process peak (MiB) |
|---|---:|---:|
| Load | 4 h 35 min 42 s | 99.2 |
| Count of nodes or relationships | 3 ms | 15 |
| Lookup by engine id | 7 ms | 14.9 |
| Lookup by a property with no index | 6.7 s | 98.7 |
| One hop | 12 ms | 16.5 |
| Two hops | 14 ms | 16.5 |
| GROUP BY city with a filter on age | 5.2 s | 88.4 |
| ORDER BY points with LIMIT 10 | 3.7 s | 91.4 |
| Shortest path | 3.4 s | 98.6 |
| Update of 1.67 million nodes | 409 s | 93.1 |

The database takes 10.76 GiB, and the load used up to 74.8 GiB of temporary files. The process was killed during the update. The database then opened with every committed row and nothing of the killed update.

A graph of a tenth of that size, 10 million nodes and 90 million relationships, loaded in 230 s at 100 MiB and in 234 s at 1 GiB.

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
