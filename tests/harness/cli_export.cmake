# CN_TEST(u_cli_export): COPY (query) TO through the program, to CSV and Parquet, and back through COPY ... FROM.
include(${CMAKE_CURRENT_LIST_DIR}/cli_common.cmake)
set(csv ${SCRATCH}/cli_${tag}_p.csv)
set(parquet ${SCRATCH}/cli_${tag}_p.parquet)

run(${common} ${db} "UNWIND range(1, 3) AS i CREATE (:P {id: i, name: 'n' + toString(i)})")
expect("the rows" 0 "-")
run(${common} --format csv ${db} "COPY (MATCH (p:P) RETURN p.id AS id, p.name AS name ORDER BY id) TO '${csv}'")
expect("to CSV" 0 "rows_written\r\n3\r\n")
file(READ ${csv} text)
if(NOT "${text}" STREQUAL "\"id\",\"name\"\n1,\"n1\"\n2,\"n2\"\n3,\"n3\"\n")
  message(SEND_ERROR "the CSV file holds [${text}]")
endif()
run(${common} --format csv ${db}
    "COPY (MATCH (p:P) RETURN p.id AS id, p.name AS name) TO '${parquet}' {format: 'parquet', outer_codec: 'snappy'}")
expect("to Parquet" 0 "rows_written\r\n3\r\n")
run(${common} --format csv ${db} "COPY (RETURN 1 AS x) TO '${csv}'")
expect("onto a file that exists" 1 "")
expect_err("onto a file that exists" "the file exists")

run(${common} ${db} "COPY C FROM '${csv}' {key: 'id', header: true}")
expect("the CSV back" 0 "-")
run(${common} ${db} "COPY Q FROM '${parquet}' {key: 'id', format: 'parquet'}")
expect("the Parquet back" 0 "-")
run(${common} --format csv ${db}
    "MATCH (p:P), (c:C {id: p.id}), (q:Q {id: p.id}) WHERE c.name = p.name AND q.name = p.name RETURN count(*) AS n")
expect("the same rows" 0 "n\r\n3\r\n")

file(REMOVE ${db} ${csv} ${parquet})
