# CN_TEST(u_cli_param_types): --param of every type, parsed by the engine through cn_bind_text.
include(${CMAKE_CURRENT_LIST_DIR}/cli_common.cmake)

run(${common} --format jsonl --param i=int:-7 --param f=float:2.5 --param b=bool:true --param s=string:a,b
    --param d=decimal:12.50 --param t=date:2024-02-29 --param dt=datetime:2024-02-29T10:11:12Z
    --param "j=json:{\"a\":[1,null]}" --param n=null: ${db}
    "RETURN $i AS i, $f AS f, $b AS b, $s AS s, $d AS d, $t AS t, $dt AS dt, $j AS j, $n AS n")
expect("every type" 0
       "{\"i\":-7,\"f\":2.5,\"b\":true,\"s\":\"a,b\",\"d\":\"12.50\",\"t\":\"2024-02-29\",\"dt\":\"2024-02-29T10:11:12Z\",\"j\":{\"a\":[1,null]},\"n\":null}\n")
run(${common} --format csv --param i=int:1 --param i=int:2 ${db} "RETURN $i AS i")
expect("a later --param of the same name wins" 0 "i\r\n2\r\n")

# Text the engine does not take as the type is a statement error; an unknown type or a null with a value a bad command
# line.
run(${common} --param i=int:x ${db} "RETURN $i")
expect("int text that is no int" 1 "")
expect_err("int text that is no int" "error 404")
run(${common} --param t=date:2024-02-30 ${db} "RETURN $t")
expect("no such date" 1 "")
run(${common} --param n=null:x ${db} "RETURN $n")
expect("null with a value" 2 "")
run(${common} --param x=list:1 ${db} "RETURN $x")
expect("unknown type" 2 "")

# 10,000 .param lines, one of them replaced, all bound by one statement.
set(script "")
set(sum "")
foreach(i RANGE 9999)
  string(APPEND script ".param p${i}=int:${i}\n")
  string(APPEND sum " + $p${i}")
endforeach()
string(SUBSTRING "${sum}" 3 -1 sum)
file(WRITE ${SCRATCH}/cli_${tag}_params.cy "${script}.param p5=int:0\nRETURN ${sum} AS s;\n")
run(${common} --format csv -f ${SCRATCH}/cli_${tag}_params.cy ${db})
expect("10,000 parameters" 0 "s\r\n49994995\r\n")
file(REMOVE ${SCRATCH}/cli_${tag}_params.cy)

file(REMOVE ${db})
