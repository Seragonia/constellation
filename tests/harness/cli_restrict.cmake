# CN_TEST(u_cli_restrict): the program on a restricted connection.
include(${CMAKE_CURRENT_LIST_DIR}/cli_common.cmake)
set(one ${SCRATCH}/cli_${tag}_one.cypher)
set(two ${SCRATCH}/cli_${tag}_two.cypher)
set(input ${SCRATCH}/cli_${tag}_input.cy)

run(${common} --create ${db} "CREATE (:P {k: 1})")
expect("create" 0 "")

# --read-only-statements refuses a write and leaves the database as it was.
run(${common} --read-only-statements ${db} "CREATE (:P {k: 2})")
expect("a write on a read-only connection" 1 "")
expect_err("a write on a read-only connection" "error 507: this connection runs read-only statements only")
run(${common} --read-only-statements --format csv ${db} "MATCH (n:P) RETURN count(n) AS c")
expect("reads on a read-only connection" 0 "c\r\n1\r\n")

# --templates-only runs two templates by .run with .param values and refuses a statement typed in place.
file(WRITE ${one} "MATCH (n:P) WHERE n.k = $k RETURN count(n) AS c")
file(WRITE ${two} "RETURN $s + '!' AS s")
file(WRITE ${input} ".param k=int:1\n.param s=string:hi\n.run one\n.run two\nRETURN 1 AS x;\n")
run(${common} --templates-only --format csv --template one=${one} --template two=${two} -f ${input} ${db})
expect("templates only" 1 "c\r\n1\r\ns\r\nhi!\r\n")
expect_err("templates only" "error 507: this connection runs templates only")

# A misspelt function names itself and the close names on standard error only.
run(${common} --format csv ${db} "RETURN tolowr('A') AS a")
expect("misspelt function" 1 "")
expect_err("misspelt function" "near: tolowr\n  did you mean: toLower")

file(REMOVE ${db} ${one} ${two} ${input})
