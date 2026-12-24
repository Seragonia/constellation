/* Generated statements over random graphs: every way to plan or to word one gives the same bag of rows. */
#include "opt.h"
#include "oracle.h"

#define A10  "aaaaaaaaaa"
#define A100 A10 A10 A10 A10 A10 A10 A10 A10 A10 A10
#define A600 A100 A100 A100 A100 A100 A100 /* longer than an index key holds */

static const char *const strings[] = {"",   "a",   "ab",  "abc", "b",      "ba",    "B",
                                      "Ab", "x y", "été", "zz",  A600 "1", A600 "2"};
static const char *const comparisons[] = {"=", "<>", "<", "<=", ">", ">="};
static const char *const regexes[] = {"a.*", ".*b", "[ab]+", "", "x|zz"};
static const char *const labels[] = {"", ":A", ":B", ":A", ":B", ":A:B", ":A|B"};
static const char *const types[] = {"", ":R", ":S", ":R", ":R|S"};
#define PICK(gen, array) ((array)[rng_below(&(gen)->rng, sizeof(array) / sizeof *(array))])

enum : uint32_t {
    NODES = 60,
    RELS = 150,
    STMTS_MAX = 5,
    PARAMS_MAX = 64,
    VARS_MAX = 12,
    STEPS_MAX = 2,
};

/* How a case is worded; its seed decides the rest. */
enum : uint32_t {
    G_PARAMS = 1u << 0,   /* constants are bound */
    G_REVERSED = 1u << 1, /* a pattern starts from its last node */
    G_MOVED = 1u << 2,    /* the filter is in a WITH after the MATCH */
    G_NO_WHERE = 1u << 3,
    G_NOT = 1u << 4,
    G_UNKNOWN = 1u << 5, /* the filter's null rows */
    G_HOPS_1 = 1u << 6,  /* so many steps for *1..3 */
    G_HOPS_2 = 2u << 6,
    G_HOPS_3 = 3u << 6,
};
enum case_kind : uint8_t { CASE_ANY, CASE_PLAIN, CASE_HOPS };

struct param {
    uint32_t type, at, len;
};
struct stmt {
    struct text text, values;
    struct param params[PARAMS_MAX];
    uint32_t n_params;
    bool ordered;
};
struct test_case {
    struct stmt stmts[STMTS_MAX];
    uint32_t n;
    bool write;
};
struct var {
    char name[8];
    bool rel;
};
struct gen {
    struct rng rng;
    uint32_t flags;
    struct stmt *out;
    struct text *to;
    struct text scratch;
    char value[700], list[2600];
    struct var vars[VARS_MAX];
    uint32_t n_vars;
};
struct digest {
    uint64_t rows, sum;
};

static struct test_case the_case;
static struct gen the_gen;

/* ---- constants ---- */

static void literal(struct gen *gen, uint32_t type, const char *value)
{
    struct stmt *out = gen->out;
    if (gen->flags & G_PARAMS) {
        if (out->n_params == PARAMS_MAX) {
            out->text.cut = true;
            return;
        }
        struct param *param = &out->params[out->n_params];
        *param = (struct param){.type = type, .at = out->values.len};
        put(&out->values, "%s", value);
        param->len = out->values.len - param->at;
        put(gen->to, "$p%u", out->n_params++);
    } else {
        put(gen->to, type == CN_TYPE_STRING ? "'%s'" : "%s", value);
    }
}

/* gen->value: one of the values a property holds, as openCypher and JSON both write it. */
static uint32_t value_text(struct gen *gen, char prop)
{
    char *out = gen->value;
    const size_t cap = sizeof gen->value;
    static const char *const floats[] = {"2.0", "2.5", "-1.5", "0.0"};
    if (prop == 'm') prop = "xxsf"[rng_below(&gen->rng, 4)];
    if (prop == 'f') {
        snprintf(out, cap, "%s", PICK(gen, floats));
        return CN_TYPE_FLOAT64;
    }
    if (prop == 's' || prop == 'k') {
        snprintf(out, cap, "%s", PICK(gen, strings));
        return CN_TYPE_STRING;
    }
    const uint32_t range = prop == 'x' ? 11 : prop == 'y' ? 40 : prop == 'w' ? 10 : NODES + 20;
    snprintf(out, cap, "%d", (int32_t)rng_below(&gen->rng, range) - (prop == 'x' ? 5 : 0));
    return CN_TYPE_INT64;
}

static void constant(struct gen *gen, char prop)
{
    literal(gen, value_text(gen, prop), gen->value);
}

static void constant_list(struct gen *gen, char prop, bool with_null)
{
    char *list = gen->list;
    size_t len = (size_t)snprintf(list, sizeof gen->list, "[");
    const uint32_t n = 1 + rng_below(&gen->rng, 4);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t type = value_text(gen, prop);
        const bool null = with_null && rng_percent(&gen->rng, 10);
        const char *quote = type == CN_TYPE_STRING && !null ? "\"" : "";
        len += (size_t)snprintf(list + len, sizeof gen->list - len, "%s%s%s%s", i == 0 ? "" : ", ", quote,
                                null ? "null" : gen->value, quote);
    }
    snprintf(list + len, sizeof gen->list - len, "]");
    literal(gen, CN_TYPE_JSON, list);
}

/* ---- expressions ---- */

static const struct var *var_new(struct gen *gen, bool rel)
{
    struct var *var = &gen->vars[gen->n_vars];
    snprintf(var->name, sizeof var->name, "%c%u", rel ? 'r' : 'n', gen->n_vars++);
    var->rel = rel;
    return var;
}

static const struct var *var_any(struct gen *gen)
{
    return &gen->vars[rng_below(&gen->rng, gen->n_vars)];
}

static const struct var *node_any(struct gen *gen)
{
    for (;;) {
        const struct var *var = var_any(gen);
        if (!var->rel) return var;
    }
}

static char prop_any(struct gen *gen, const struct var *var)
{
    return var->rel ? "wwk"[rng_below(&gen->rng, 3)] : "xxyyssmi"[rng_below(&gen->rng, 8)];
}

static const char *prop_name(char prop)
{
    static const char names[][2] = {"x", "y", "s", "m", "w", "k"};
    for (uint32_t i = 0; i < sizeof names / sizeof *names; i++)
        if (names[i][0] == prop) return names[i];
    return "id";
}

static void compare(struct gen *gen, const struct var *var, char prop, const char *op)
{
    put(gen->to, "%s.%s %s ", var->name, prop_name(prop), op);
    constant(gen, prop);
}

/* A condition an index can serve, on one property or on the two of a composite index. */
static void seekable(struct gen *gen, const struct var *var)
{
    const char prop = prop_any(gen, var);
    const char text = var->rel ? 'k' : 's', number = var->rel ? 'w' : 'y';
    switch (rng_below(&gen->rng, 14)) {
    case 0:
        constant(gen, prop);
        put(gen->to, " %s %s.%s", PICK(gen, comparisons), var->name, prop_name(prop));
        break;
    case 1:
        compare(gen, var, number, rng_percent(&gen->rng, 50) ? ">=" : ">");
        put(gen->to, " AND ");
        compare(gen, var, number, rng_percent(&gen->rng, 50) ? "<=" : "<");
        break;
    case 2: compare(gen, var, text, "STARTS WITH"); break;
    case 3:
        compare(gen, var, text, ">");
        put(gen->to, " AND ");
        compare(gen, var, text, "<=");
        break;
    case 4:
        compare(gen, var, var->rel ? 'k' : 'x', "=");
        put(gen->to, " AND ");
        compare(gen, var, var->rel ? 'w' : 's',
                var->rel || rng_percent(&gen->rng, 60) ? PICK(gen, comparisons) : "STARTS WITH");
        break;
    case 5:
        compare(gen, var, number, "=");
        put(gen->to, " AND ");
        compare(gen, var, var->rel ? 'k' : 'x', PICK(gen, comparisons));
        break;
    case 6:
        put(gen->to, "%s.%s IN ", var->name, prop_name(prop));
        constant_list(gen, prop, true);
        break;
    case 7:
        compare(gen, var, prop, "=");
        put(gen->to, " OR ");
        compare(gen, var, prop, "=");
        break;
    case 8:
        put(gen->to, "%s.%s IS %sNULL", var->name, prop_name(prop), rng_percent(&gen->rng, 50) ? "NOT " : "");
        break;
    case 9: // another type than the property's
        put(gen->to, "%s.%s %s ", var->name, prop_name(number), PICK(gen, comparisons));
        constant(gen, rng_percent(&gen->rng, 50) ? 's' : 'f');
        break;
    case 10:
        put(gen->to, "%s.%s =~ ", var->name, prop_name(text));
        literal(gen, CN_TYPE_STRING, PICK(gen, regexes));
        break;
    case 11: // a call that gives one value for the whole statement
        put(gen->to, "%s.%s %s toLower(", var->name, prop_name(text), PICK(gen, comparisons));
        constant(gen, text);
        put(gen->to, ")");
        break;
    default: compare(gen, var, prop, PICK(gen, comparisons)); break;
    }
}

static void int_atom(struct gen *gen)
{
    const struct var *var = var_any(gen);
    if (rng_percent(&gen->rng, 15))
        constant(gen, 'x');
    else
        put(gen->to, "%s.%s", var->name, var->rel ? "w" : prop_name("xyi"[rng_below(&gen->rng, 3)]));
}

static void int_expr(struct gen *gen)
{
    static const char *const operators[] = {" + ", " - ", " * "};
    switch (rng_below(&gen->rng, 6)) {
    case 0:
        put(gen->to, "(");
        int_atom(gen);
        put(gen->to, "%s", PICK(gen, operators));
        int_atom(gen);
        put(gen->to, ")");
        break;
    case 1:
        put(gen->to, "coalesce(");
        int_atom(gen);
        put(gen->to, ", ");
        constant(gen, 'x');
        put(gen->to, ")");
        break;
    case 2: put(gen->to, "size(%s.s)", node_any(gen)->name); break;
    case 3:
        put(gen->to, "CASE WHEN ");
        int_atom(gen);
        put(gen->to, " > ");
        constant(gen, 'x');
        put(gen->to, " THEN ");
        int_atom(gen);
        put(gen->to, " ELSE ");
        int_atom(gen);
        put(gen->to, " END");
        break;
    default: int_atom(gen); break;
    }
}

static void condition(struct gen *gen)
{
    static const char *const joins[] = {" AND ", " AND ", " OR ", " XOR "};
    const uint32_t terms = 1 + rng_below(&gen->rng, 3);
    for (uint32_t i = 0; i < terms; i++) {
        if (i != 0) put(gen->to, "%s", PICK(gen, joins));
        put(gen->to, "%s", rng_percent(&gen->rng, 15) ? "NOT (" : "(");
        const uint32_t kind = rng_below(&gen->rng, 10);
        if (kind < 6) {
            seekable(gen, var_any(gen));
        } else if (kind == 6) {
            const struct var *left = node_any(gen), *right = node_any(gen);
            const char *prop = prop_name(prop_any(gen, left));
            put(gen->to, "%s.%s %s %s.%s", left->name, prop, PICK(gen, comparisons), right->name, prop);
        } else {
            int_expr(gen);
            put(gen->to, " %s ", PICK(gen, comparisons));
            int_expr(gen);
        }
        put(gen->to, ")");
    }
}

/* ---- clauses ---- */

static void where(struct gen *gen)
{
    const uint32_t from = gen->scratch.len;
    if (!(gen->flags & G_NO_WHERE)) {
        put(gen->to, "%s WHERE ", gen->flags & G_MOVED ? " WITH *" : "");
        put(gen->to, "%s", gen->flags & G_NOT ? "NOT (" : gen->flags & G_UNKNOWN ? "(" : "");
    } else {
        gen->to = &gen->scratch;
    }
    condition(gen);
    gen->to = &gen->out->text;
    gen->scratch.len = from;
    if (!(gen->flags & G_NO_WHERE))
        put(gen->to, "%s", gen->flags & G_NOT ? ")" : gen->flags & G_UNKNOWN ? ") IS NULL" : "");
}

/* A pattern of up to steps relationships, or one of 1 to 3 hops. */
static void pattern(struct gen *gen, uint32_t steps, bool hops)
{
    struct {
        uint32_t from, to;
    } node[STEPS_MAX + 1];
    char rel[STEPS_MAX][24];
    uint32_t direction[STEPS_MAX];
    gen->to = &gen->scratch;
    for (uint32_t i = 0; i <= steps; i++) {
        node[i].from = gen->scratch.len;
        if (i == 0 && gen->n_vars != 0 && rng_percent(&gen->rng, 60)) {
            put(gen->to, "%s", node_any(gen)->name);
        } else {
            put(gen->to, "%s%s", var_new(gen, false)->name, PICK(gen, labels));
            if (rng_percent(&gen->rng, 15)) {
                put(gen->to, " {x: ");
                constant(gen, 'x');
                put(gen->to, "}");
            }
        }
        node[i].to = gen->scratch.len;
        if (i == steps) break;
        direction[i] = rng_below(&gen->rng, 3);
        const char *type = PICK(gen, types);
        if (hops)
            snprintf(rel[i], sizeof rel[i], "%s", type);
        else
            snprintf(rel[i], sizeof rel[i], "%s%s", var_new(gen, true)->name, type);
    }
    gen->to = &gen->out->text;
    const bool reversed = (gen->flags & G_REVERSED) != 0;
    const uint32_t fixed = gen->flags / G_HOPS_1 % 4;
    for (uint32_t i = 0; i <= steps; i++) {
        const uint32_t at = reversed ? steps - i : i;
        put(gen->to, "(%.*s)", (int)(node[at].to - node[at].from), gen->scratch.at + node[at].from);
        if (i == steps) break;
        const uint32_t step = reversed ? at - 1 : at;
        const bool left = direction[step] == (reversed ? 0u : 1u), right = direction[step] == (reversed ? 1u : 0u);
        for (uint32_t k = 0; k < (hops && fixed != 0 ? fixed : 1); k++)
            put(gen->to, "%s%s-[%s%s]-%s", k == 0 ? "" : "()", left ? "<" : "", rel[step],
                hops && fixed == 0 ? "*1..3" : "", right ? ">" : "");
    }
}

static void returns(struct gen *gen)
{
    put(gen->to, " RETURN ");
    for (uint32_t i = 0; i < gen->n_vars; i++)
        put(gen->to, "%s.%s AS c%u, ", gen->vars[i].name, gen->vars[i].rel ? "eid" : "id", i);
    int_expr(gen);
    const struct var *var = var_any(gen);
    put(gen->to, " AS e, %s.%s AS p", var->name, prop_name(prop_any(gen, var)));
}

static void grouped(struct gen *gen)
{
    const struct var *key = node_any(gen), *other = node_any(gen);
    const char *prop = rng_percent(&gen->rng, 50) ? "x" : "s";
    switch (rng_below(&gen->rng, 5)) {
    case 0: put(gen->to, " RETURN DISTINCT %s.x AS a, %s.s AS b", key->name, other->name); break;
    case 1: put(gen->to, " RETURN count(*) AS c"); break;
    case 2: put(gen->to, " WITH %s.%s AS k, count(*) AS c WHERE c > 1 RETURN k, c", key->name, prop); break;
    default:
        if (rng_percent(&gen->rng, 60))
            put(gen->to, " RETURN %s.%s AS k, ", key->name, prop);
        else
            put(gen->to, " RETURN ");
        put(gen->to, "count(*) AS c, min(%s.y) AS lo, max(%s.s) AS hi, count(DISTINCT %s.x) AS d, sum(", other->name,
            other->name, other->name);
        int_atom(gen);
        put(gen->to, ") AS t");
        break;
    }
}

/* The sort's last key is unique, or its only key is the whole row: one answer in one order. */
static void read_ordered(struct gen *gen)
{
    const bool rel = rng_percent(&gen->rng, 25);
    const struct var *var = var_new(gen, rel);
    if (rel)
        put(gen->to, "MATCH ()-[%s%s]->()", var->name, PICK(gen, types));
    else
        put(gen->to, "MATCH (%s%s)", var->name, PICK(gen, labels));
    if (rng_percent(&gen->rng, 60)) {
        put(gen->to, " WHERE ");
        seekable(gen, var);
    }
    const char *down = rng_percent(&gen->rng, 40) ? " DESC" : "";
    const char *id = rel ? "eid" : "id", *number = rel ? "w" : "y";
    switch (rng_below(&gen->rng, 4)) {
    case 0: put(gen->to, " RETURN %s.%s AS k ORDER BY k%s", var->name, number, down); break;
    case 1:
        put(gen->to, " RETURN %s.%s AS k, %s.%s AS j, %s.%s AS i ORDER BY k%s, j%s, i", var->name, rel ? "k" : "y",
            var->name, rel ? "w" : "x", var->name, id, down, down);
        break;
    default:
        put(gen->to, " RETURN %s.%s AS k, %s.%s AS i ORDER BY k%s, i%s", var->name, prop_name(prop_any(gen, var)),
            var->name, id, down, rng_percent(&gen->rng, 70) ? down : "");
        break;
    }
    if (rng_percent(&gen->rng, 25)) put(gen->to, " SKIP %u", rng_below(&gen->rng, 10));
    if (rng_percent(&gen->rng, 75)) put(gen->to, " LIMIT %u", 1 + rng_below(&gen->rng, 20));
    gen->out->ordered = true;
}

/* A key for each row, from a list or from another match. */
static void read_per_row(struct gen *gen)
{
    static const char *const seeks[] = {"=", "=", "=", "<", ">="};
    const char *match = rng_percent(&gen->rng, 25) ? "OPTIONAL MATCH" : "MATCH";
    const char *op = PICK(gen, seeks);
    if (rng_percent(&gen->rng, 50)) {
        const bool rel = rng_percent(&gen->rng, 30);
        const char prop = rel ? "wk"[rng_below(&gen->rng, 2)] : prop_any(gen, &(struct var){0});
        put(gen->to, "UNWIND ");
        constant_list(gen, prop, true);
        put(gen->to, " AS v %s ", match);
        const struct var *var = var_new(gen, rel);
        if (rel)
            put(gen->to, "()-[%s:%s]->()", var->name, rng_percent(&gen->rng, 50) ? "R" : "S");
        else
            put(gen->to, "(%s%s)", var->name, PICK(gen, labels));
        put(gen->to, " WHERE %s.%s %s v", var->name, prop_name(prop), op);
        put(gen->to, " RETURN v, %s.%s AS i", var->name, rel ? "eid" : "id");
        return;
    }
    const struct var *outer = var_new(gen, false);
    put(gen->to, "MATCH (%s%s) WHERE ", outer->name, PICK(gen, labels));
    seekable(gen, outer);
    const struct var *inner = var_new(gen, false);
    put(gen->to, " %s (%s%s", match, inner->name, rng_percent(&gen->rng, 50) ? ":A" : ":B");
    if (rng_percent(&gen->rng, 40)) {
        put(gen->to, " {x: %s.x, s: %s.s})", outer->name, outer->name);
    } else {
        const char *prop = prop_name("xysm"[rng_below(&gen->rng, 4)]);
        put(gen->to, ") WHERE %s.%s %s %s.%s", inner->name, prop, op, outer->name, prop);
        if (rng_percent(&gen->rng, 40)) put(gen->to, " AND %s.x >= %s.x", inner->name, outer->name);
    }
    returns(gen);
}

/* The nodes of a scan, one relationship, or a path of a few, then sorted, made distinct or counted by node. A sort's
 * keys give the nodes, and rows of the same nodes are equal. */
static void read_reduced(struct gen *gen)
{
    static const char *const hops[] = {"", "", "", "*0..3", "*1..3", "*0..2"};
    static const char *const of_scan[] = {
        " WITH DISTINCT a, a.x AS x RETURN a.id AS i, x",
        " WITH DISTINCT a.x AS x, a.s AS s RETURN x, count(*) AS c",
        " WITH a, a.x AS x, a.s AS s, count(*) AS c RETURN a.id AS i, a.m AS m, x, s, c",
        " WITH a.x AS x, a.s AS s, count(*) AS c RETURN DISTINCT s, x",
        " WITH a.x AS x, a.s AS s, count(*) AS c RETURN DISTINCT x",
        " RETURN a.x AS x, count(*) AS c, count(a) AS n",
    };
    static const char *const of_pair[] = {
        " RETURN DISTINCT b.id AS i, b.m AS m",
        " RETURN DISTINCT a.id AS i, b.id AS j",
        " RETURN count(DISTINCT b) AS c, count(DISTINCT b.x) AS d",
        " RETURN a.x AS x, count(DISTINCT b) AS c",
        " RETURN a.s AS s, count(*) AS c",
        " WITH a, count(r) AS c RETURN a.id AS i, a.s AS s, c",
        " WITH b, count(*) AS c, count(a) AS d RETURN b.id AS i, b.x AS x, c, d",
    };
    static const char *const sorted[] = {
        " RETURN a.id AS i, a.s AS s, b.id AS j, b.m AS m ORDER BY i, j",
        " RETURN a.id AS i, b.id AS j, b.s AS s, b.x AS x, a.y AS y ORDER BY y DESC, j, i DESC",
        " RETURN a.m AS m, b.y AS y, b.s AS s ORDER BY b.id DESC, a.id",
    };
    const struct var a = {.name = "a"};
    const bool pair = rng_percent(&gen->rng, 75), optional = pair && rng_percent(&gen->rng, 25);
    put(gen->to, "MATCH (a%s)%s", PICK(gen, labels), optional ? " OPTIONAL MATCH (a)" : "");
    if (pair) {
        const uint32_t direction = rng_below(&gen->rng, 3);
        put(gen->to, "%s-[r%s%s]-%s(b%s)", direction == 1 ? "<" : "", PICK(gen, types), PICK(gen, hops),
            direction == 0 ? ">" : "", PICK(gen, labels));
    }
    if (rng_percent(&gen->rng, 40)) {
        put(gen->to, " WHERE ");
        seekable(gen, &a);
    }
    if (!pair || rng_percent(&gen->rng, 25)) {
        put(gen->to, "%s", PICK(gen, of_scan));
    } else if (rng_percent(&gen->rng, 70)) {
        put(gen->to, "%s", PICK(gen, of_pair));
    } else {
        put(gen->to, "%s", PICK(gen, sorted));
        if (rng_percent(&gen->rng, 25)) put(gen->to, " SKIP %u", rng_below(&gen->rng, 10));
        put(gen->to, " LIMIT %u", 1 + rng_below(&gen->rng, 40));
        gen->out->ordered = true;
    }
}

static struct stmt *stmt_next(struct gen *gen, struct test_case *test)
{
    struct stmt *out = &test->stmts[test->n++];
    out->text.len = out->values.len = out->n_params = 0;
    out->text.cut = out->values.cut = out->ordered = false;
    gen->out = out;
    gen->to = &out->text;
    gen->scratch.len = gen->n_vars = 0;
    return out;
}

static void read_plain(struct gen *gen, bool hops)
{
    put(gen->to, "MATCH ");
    pattern(gen, hops ? 1 : rng_below(&gen->rng, STEPS_MAX + 1), hops);
    if (!hops && rng_percent(&gen->rng, 30)) {
        put(gen->to, " MATCH ");
        pattern(gen, 1, false);
    }
    where(gen);
}

static void read_any(struct gen *gen)
{
    const uint32_t kind = rng_below(&gen->rng, 13);
    if (kind >= 10) {
        read_reduced(gen);
        return;
    }
    if (kind < 2) {
        read_ordered(gen);
        return;
    }
    if (kind < 4) {
        read_per_row(gen);
        return;
    }
    read_plain(gen, kind == 4);
    if (kind == 5) {
        put(gen->to, " OPTIONAL MATCH ");
        pattern(gen, 1, false);
        if (rng_percent(&gen->rng, 50)) where(gen);
    }
    if (kind < 8)
        returns(gen);
    else
        grouped(gen);
}

/* Order of its input rows never matters: constants, or a change of the row's own element. */
static void write_any(struct gen *gen)
{
    const char *label = rng_percent(&gen->rng, 50) ? "A" : "B";
    const uint32_t kind = rng_below(&gen->rng, 10);
    if (kind < 3) {
        static const char keys[] = "xysi";
        const char prop = keys[rng_below(&gen->rng, 4)];
        put(gen->to, "UNWIND ");
        constant_list(gen, prop, false);
        put(gen->to, " AS v MERGE (n:%s {%s: v", label, prop_name(prop));
        if (kind == 2 && prop != 'i') { // a taken id with another value would break the constraint on id
            put(gen->to, ", %s: ", prop == 's' ? "x" : "s");
            constant(gen, prop == 's' ? 'x' : 's');
        }
        put(gen->to, "}) ON CREATE SET n.m = 7 ON MATCH SET n.y = coalesce(n.y, 0) + 1");
        return;
    }
    if (kind == 3) {
        put(gen->to, "MATCH (m:B) WHERE m.y IS NOT NULL MERGE (n:A {y: m.y}) ON CREATE SET n.m = 7");
        return;
    }
    if (kind == 4) {
        put(gen->to, "MATCH (a:%s {x: ", label);
        constant(gen, 'x');
        put(gen->to, "}), (b:B {y: ");
        constant(gen, 'y');
        put(gen->to, "}) MERGE (a)-[r:R {w: ");
        constant(gen, 'w');
        put(gen->to, "}]->(b) ON CREATE SET r.k = 'ab' ON MATCH SET r.k = 'b'");
        return;
    }
    const bool rel = kind == 5;
    const struct var *var = var_new(gen, rel);
    if (rel)
        put(gen->to, "MATCH ()-[%s:%s]->() WHERE ", var->name, rng_percent(&gen->rng, 50) ? "R" : "S");
    else
        put(gen->to, "MATCH (%s:%s) WHERE ", var->name, label);
    seekable(gen, var);
    static const char *const node_writes[] = {
        " SET %s.y = %s.y + 3", " SET %s.x = %s.y", " SET %s.s = 'ab'", " SET %s.m = %s.s", " REMOVE %s.x",
        " DETACH DELETE %s",    " SET %s:A",        " REMOVE %s:B",     " SET %s.y = null"};
    static const char *const rel_writes[] = {" SET %s.w = %s.w + 1", " SET %s.k = 'abc'", " DELETE %s"};
    const char *write = rel ? PICK(gen, rel_writes) : PICK(gen, node_writes);
    for (const char *at = write; *at != 0; at++) {
        if (at[0] == '%' && at[1] == 's') {
            put(gen->to, "%s", var->name);
            at++;
        } else {
            put(gen->to, "%c", *at);
        }
    }
}

static struct test_case *case_build(uint64_t seed, uint32_t flags, enum case_kind kind)
{
    struct gen *gen = &the_gen;
    struct test_case *test = &the_case;
    gen->rng.state = seed;
    gen->flags = flags;
    gen->scratch.cut = false;
    test->n = 0;
    test->write = false;
    if (kind != CASE_ANY) {
        stmt_next(gen, test);
        read_plain(gen, kind == CASE_HOPS);
        returns(gen);
        return test;
    }
    test->write = rng_percent(&gen->rng, 35);
    if (test->write) {
        stmt_next(gen, test);
        write_any(gen);
    }
    for (uint32_t i = 0; i < 2; i++) {
        stmt_next(gen, test);
        read_any(gen);
    }
    if (test->write) {
        stmt_next(gen, test);
        put(gen->to, "MATCH (n) RETURN n:A AS a, n:B AS b, n.id AS id, n.x AS x, n.y AS y, n.s AS s, n.m AS m");
        stmt_next(gen, test);
        put(gen->to, "MATCH (a)-[r]->(b) RETURN a.id AS a, b.id AS b, type(r) AS t, r.eid AS e, r.w AS w, r.k AS k");
    }
    return test;
}

/* ---- runs ---- */

static uint64_t hash_bytes(uint64_t hash, const void *bytes, uint64_t len)
{
    for (uint64_t i = 0; i < len; i++) hash = (hash ^ ((const uint8_t *)bytes)[i]) * 0x100000001b3u;
    return hash;
}

static bool hash_cell(uint64_t *hash, const cn_value *cell)
{
    *hash = hash_bytes(*hash, &cell->type, sizeof cell->type);
    switch (cell->type) {
    case CN_TYPE_NULL: return true;
    case CN_TYPE_BOOL: *hash = hash_bytes(*hash, &cell->u.boolean, 1); return true;
    case CN_TYPE_INT64: *hash = hash_bytes(*hash, &cell->u.i64, 8); return true;
    case CN_TYPE_FLOAT64: *hash = hash_bytes(*hash, &cell->u.f64, 8); return true;
    case CN_TYPE_STRING:
        *hash = hash_bytes(hash_bytes(*hash, &cell->u.bytes.len, 8), cell->u.bytes.ptr, cell->u.bytes.len);
        return (cell->flags & CN_VALUE_LARGE) == 0;
    default: return false;
    }
}

static cn_status batch_digest(cn_batch batch, uint32_t columns, bool ordered, struct digest *out)
{
    uint32_t rows = 0;
    CN_TRY(cn_batch_rows(batch, &rows));
    for (uint32_t row = 0; row < rows; row++) {
        uint64_t hash = 0xcbf29ce484222325u;
        for (uint32_t col = 0; col < columns; col++) {
            cn_value cell;
            CN_TRY(cn_batch_value(batch, col, row, &cell));
            if (!hash_cell(&hash, &cell)) return CN_ERR_UNSUPPORTED;
        }
        out->rows++;
        if (ordered) hash += out->rows;
        out->sum += rng_next(&(struct rng){hash});
    }
    return CN_OK;
}

static cn_status stmt_run(cn_conn conn, const struct stmt *in, struct digest *out, cn_error *error)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    *out = (struct digest){0};
    if (in->text.cut || in->values.cut) return CN_ERR_LIMIT_TOO_SMALL;
    CN_TRY(cn_prepare(conn, CN_LANG_OPENCYPHER, in->text.at, in->text.len, 0, &stmt, error));
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && i < in->n_params; i++) {
        char name[8];
        const int len = snprintf(name, sizeof name, "p%u", i);
        const struct param *param = &in->params[i];
        status = cn_bind_text(stmt, name, (uint64_t)len, param->type, in->values.at + param->at, param->len, error);
    }
    if (status == CN_OK) status = cn_execute(stmt, &result, error);
    if (status == CN_OK) {
        uint32_t columns = 0;
        status = cn_result_column_count(result, &columns);
        while (status == CN_OK && (status = cn_result_next(result, &batch, error)) == CN_OK) {
            status = batch_digest(batch, columns, in->ordered, out);
            cn_batch_release(batch);
        }
        if (status == CN_EOF) status = CN_OK;
        const cn_status closed = cn_result_close(result);
        if (status == CN_OK) status = closed;
    }
    const cn_status closed = cn_stmt_close(stmt);
    return status == CN_OK ? closed : status;
}

static void case_print(const struct test_case *test, uint64_t seed)
{
    printf("  seed %llu\n", (unsigned long long)seed);
    for (uint32_t i = 0; i < test->n; i++) {
        const struct stmt *stmt = &test->stmts[i];
        printf("  %.*s\n", (int)stmt->text.len, stmt->text.at);
        for (uint32_t p = 0; p < stmt->n_params; p++)
            printf("    $p%u = %.*s\n", p, (int)stmt->params[p].len, stmt->values.at + stmt->params[p].at);
    }
}

/* A write case is rolled back: every case of a seed finds the same graph. False, with the case printed, on an error. */
static bool case_run(cn_conn conn, uint64_t seed, uint32_t flags, enum case_kind kind, struct digest *out)
{
    const struct test_case *test = case_build(seed, flags, kind);
    cn_error error = {0};
    *out = (struct digest){0};
    cn_status status = test->write ? cn_begin(conn, 0, &error) : CN_OK;
    uint32_t done = 0;
    for (; status == CN_OK && done < test->n; done++) {
        struct digest one;
        status = stmt_run(conn, &test->stmts[done], &one, &error);
        out->rows += one.rows;
        out->sum = test->n == 1 ? one.sum : rng_next(&(struct rng){out->sum}) + one.sum;
    }
    if (test->write) {
        const cn_status rolled = cn_rollback(conn);
        if (status == CN_OK) status = rolled;
    }
    if (status == CN_OK) return true;
    printf("  status %u, statement %u: %s\n", status, done, cn_error_message(&error));
    case_print(test, seed);
    return false;
}

static bool same(struct digest left, struct digest right)
{
    return left.rows == right.rows && left.sum == right.sum;
}

/* ---- graphs ---- */

static void props_put(struct gen *gen, const char *props)
{
    for (const char *prop = props; *prop != 0; prop++) {
        if (rng_percent(&gen->rng, 15)) continue;
        const bool string = value_text(gen, *prop) == CN_TYPE_STRING;
        put(gen->to, string ? ", %s: '%s'" : ", %s: %s", prop_name(*prop), gen->value);
    }
}

static bool graph_load(cn_conn conn, uint64_t seed)
{
    struct gen *gen = &the_gen;
    struct test_case *test = &the_case;
    struct digest none;
    cn_error error = {0};
    gen->rng.state = seed;
    gen->flags = 0;
    cn_status status = cn_begin(conn, 0, &error);
    static const char *const label_sets[] = {":A", ":A", ":B", ":B", ":A:B", ""};
    for (uint32_t i = 0; status == CN_OK && i < NODES; i++) {
        test->n = 0;
        const struct stmt *stmt = stmt_next(gen, test);
        put(gen->to, "CREATE (%s {id: %u", PICK(gen, label_sets), i);
        props_put(gen, "xysm");
        put(gen->to, "})");
        status = stmt_run(conn, stmt, &none, &error);
    }
    for (uint32_t i = 0; status == CN_OK && i < RELS; i++) {
        test->n = 0;
        const struct stmt *stmt = stmt_next(gen, test);
        const uint32_t from = rng_percent(&gen->rng, 8) ? 0 : rng_below(&gen->rng, NODES);
        put(gen->to, "MATCH (a {id: %u}), (b {id: %u}) CREATE (a)-[:%s {eid: %u", from, rng_below(&gen->rng, NODES),
            rng_percent(&gen->rng, 60) ? "R" : "S", i);
        props_put(gen, "wk");
        put(gen->to, "}]->(b)");
        status = stmt_run(conn, stmt, &none, &error);
    }
    if (status == CN_OK) status = cn_commit(conn, nullptr, &error);
    if (status != CN_OK) printf("  load, seed %llu: %s\n", (unsigned long long)seed, cn_error_message(&error));
    return status == CN_OK;
}

static const char *const indexes[][2] = {
    {"CREATE INDEX i0 FOR (n:A) ON (n.x)", "DROP INDEX i0"},
    {"CREATE INDEX i1 FOR (n:A) ON (n.s)", "DROP INDEX i1"},
    {"CREATE INDEX i2 FOR (n:A) ON (n.x, n.s)", "DROP INDEX i2"},
    {"CREATE INDEX i3 FOR (n:A) ON (n.y, n.x)", "DROP INDEX i3"},
    {"CREATE INDEX i4 FOR (n:A) ON (n.m)", "DROP INDEX i4"},
    {"CREATE INDEX i5 FOR (n:B) ON (n.y)", "DROP INDEX i5"},
    {"CREATE INDEX i6 FOR (n:B) ON (n.s, n.y)", "DROP INDEX i6"},
    {"CREATE INDEX i7 FOR (n:B) ON (n.x)", "DROP INDEX i7"},
    {"CREATE INDEX i8 FOR ()-[r:R]-() ON (r.w)", "DROP INDEX i8"},
    {"CREATE INDEX i9 FOR ()-[r:S]-() ON (r.k, r.w)", "DROP INDEX i9"},
    {"CREATE CONSTRAINT c0 FOR (n:A) REQUIRE n.id IS UNIQUE", "DROP CONSTRAINT c0"},
    {"CREATE CONSTRAINT c1 FOR (n:B) REQUIRE n.id IS UNIQUE", "DROP CONSTRAINT c1"},
};
enum : uint32_t { INDEXES = sizeof indexes / sizeof *indexes };

/* Action 0 creates, 1 drops, those of mask with this remainder modulo 2. */
static bool index_all(cn_conn conn, uint32_t mask, uint32_t action, uint32_t odd)
{
    for (uint32_t i = 0; i < INDEXES; i++) {
        if (!(mask >> i & 1) || i % 2 != odd) continue;
        const cn_status status = exec_text(conn, indexes[i][action]);
        if (status == CN_OK) continue;
        printf("  status %u: %s\n", status, indexes[i][action]);
        return false;
    }
    return true;
}

struct bench {
    char path[CN_TEST_PATH];
    cn_db db;
    cn_conn conn;
    uint32_t mask;
};

/* Half of the indexes are built over the graph, half are maintained by its load. */
static bool bench_open(struct bench *bench, uint64_t seed, bool analyze)
{
    scratch_path(bench->path, sizeof bench->path, "oracle");
    if (db_open_at(bench->path, &bench->db) != CN_OK || cn_connect(bench->db, &bench->conn, nullptr) != CN_OK)
        return false;
    bench->mask = (uint32_t)(rng_next(&(struct rng){seed}) | rng_next(&(struct rng){seed + 1}));
    return index_all(bench->conn, bench->mask, 0, 0) && graph_load(bench->conn, seed) &&
           index_all(bench->conn, bench->mask, 0, 1) &&
           (!analyze || exec_text(bench->conn, "CALL db.analyze()") == CN_OK);
}

/* The same file at another number of workers, with little or much memory. */
static bool bench_reopen(struct bench *bench, uint32_t threads, bool smallest)
{
    cn_open_options options = {.struct_size = sizeof options,
                               .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .memory_limit = 256ull << 20,
                               .threads = threads};
    if (cn_disconnect(bench->conn) != CN_OK || cn_close(bench->db) != CN_OK) return false;
    if (smallest) options.memory_limit = api_minimum_memory(threads);
    return cn_open(bench->path, strlen(bench->path), &options, &bench->db, nullptr) == CN_OK &&
           cn_connect(bench->db, &bench->conn, nullptr) == CN_OK;
}

static bool bench_close(struct bench *bench)
{
    const bool closed = cn_disconnect(bench->conn) == CN_OK && all_closed(bench->db) && cn_close(bench->db) == CN_OK;
    cn_test_remove(bench->path);
    return closed;
}

static uint64_t case_seed(uint64_t seed, uint32_t graph, uint32_t i)
{
    return rng_next(&(struct rng){seed * 1000003 + graph}) + i;
}

static uint32_t case_flags(uint64_t seed)
{
    return rng_percent(&(struct rng){~seed}, 30) ? G_PARAMS : 0;
}

/* Every case of a graph runs before and after change. */
enum change : uint8_t { CHANGE_REWRITES, CHANGE_INDEXES, CHANGE_STATISTICS, CHANGE_RESOURCES };
enum : uint32_t { CASES = 150 };

static bool graph_equal(struct bench *bench, enum change change, uint64_t seed, uint32_t graph)
{
    static struct digest before[CASES];
    uint32_t with_rows = 0, wrong = 0;
    for (uint32_t i = 0; i < CASES; i++) {
        const uint64_t at = case_seed(seed, graph, i);
        if (!case_run(bench->conn, at, case_flags(at), CASE_ANY, &before[i])) return false;
        with_rows += before[i].rows != 0;
    }
    if (with_rows < CASES / 2) return false;
    if (change == CHANGE_REWRITES && api_db_opt_flags(bench->db, OPT_REWRITES_OFF) != CN_OK) return false;
    if (change == CHANGE_INDEXES &&
        !(index_all(bench->conn, bench->mask, 1, 0) && index_all(bench->conn, bench->mask, 1, 1)))
        return false;
    if (change == CHANGE_STATISTICS && exec_text(bench->conn, "CALL db.analyze()") != CN_OK) return false;
    if (change == CHANGE_RESOURCES && !bench_reopen(bench, graph % 2 == 0 ? 1 : 4, graph % 3 != 2)) return false;
    for (uint32_t i = 0; i < CASES; i++) {
        const uint64_t at = case_seed(seed, graph, i);
        struct digest after;
        if (!case_run(bench->conn, at, case_flags(at), CASE_ANY, &after)) return false;
        if (same(before[i], after)) continue;
        printf("  graph %u, indexes %x: %llu rows, then %llu\n", graph, bench->mask, (unsigned long long)before[i].rows,
               (unsigned long long)after.rows);
        case_print(&the_case, at);
        wrong++;
    }
    return wrong == 0;
}

static bool changed_equal(enum change change)
{
    const uint64_t seed = oracle_env("CN_ORACLE_SEED", 1), rounds = oracle_env("CN_ORACLE_ROUNDS", 3);
    for (uint32_t graph = 0; graph < rounds; graph++) {
        struct bench bench;
        const bool equal = bench_open(&bench, case_seed(seed, graph, 0), change != CHANGE_STATISTICS) &&
                           graph_equal(&bench, change, seed, graph);
        if (!bench_close(&bench) || !equal) return false;
    }
    return true;
}

CN_TEST(x_opt_rewrites_off_equal)
{
    CN_CHECK(changed_equal(CHANGE_REWRITES));
}

CN_TEST(x_opt_no_index_equal)
{
    CN_CHECK(changed_equal(CHANGE_INDEXES));
}

CN_TEST(x_opt_no_stats_equal)
{
    CN_CHECK(changed_equal(CHANGE_STATISTICS));
}

CN_TEST(x_op_any_n_any_ram)
{
    CN_CHECK(changed_equal(CHANGE_RESOURCES));
}

/* ---- relations between wordings ---- */

struct relation {
    const char *name;
    enum case_kind kind;
    uint32_t whole;
    uint32_t n;
    uint32_t parts[3];
};

/* The bag of the whole wording is the sum of the bags of the parts. */
static bool relation_holds(cn_conn conn, const struct relation *relation, uint64_t seed, bool *holds)
{
    struct digest whole, sum = {0};
    if (!case_run(conn, seed, relation->whole, relation->kind, &whole)) return false;
    for (uint32_t i = 0; i < relation->n; i++) {
        struct digest part;
        if (!case_run(conn, seed, relation->parts[i], relation->kind, &part)) return false;
        sum.rows += part.rows;
        sum.sum += part.sum;
    }
    *holds = same(whole, sum);
    return true;
}

CN_TEST(x_opt_relations)
{
    static const struct relation relations[] = {
        {"filter partition", CASE_PLAIN, G_NO_WHERE, 3, {0, G_NOT, G_UNKNOWN}},
        {"moved filter", CASE_PLAIN, 0, 1, {G_MOVED}},
        {"hops", CASE_HOPS, 0, 3, {G_HOPS_1, G_HOPS_2, G_HOPS_3}},
        {"parameters", CASE_ANY, 0, 1, {G_PARAMS}},
        {"reversed", CASE_PLAIN, 0, 1, {G_REVERSED}},
        {"reversed hops", CASE_HOPS, 0, 1, {G_REVERSED}},
    };
    const uint64_t seed = oracle_env("CN_ORACLE_SEED", 1), rounds = oracle_env("CN_ORACLE_ROUNDS", 2);
    for (uint32_t graph = 0; graph < rounds; graph++) {
        struct bench bench;
        CN_CHECK(bench_open(&bench, case_seed(seed, graph, 0), true));
        for (uint32_t i = 0; i < 60 * (sizeof relations / sizeof *relations); i++) {
            const struct relation *relation = &relations[i % (sizeof relations / sizeof *relations)];
            const uint64_t at = case_seed(seed, graph, i);
            bool holds = false;
            CN_CHECK(relation_holds(bench.conn, relation, at, &holds));
            if (!holds) {
                printf("  %s, graph %u, indexes %x\n", relation->name, graph, bench.mask);
                case_build(at, relation->whole, relation->kind);
                case_print(&the_case, at);
            }
            CN_CHECK(holds);
        }
        // Rows whose filter is null are missing on the right: a check that accepts this one checks nothing.
        const struct relation wrong = {"wrong", CASE_PLAIN, G_NO_WHERE, 2, {0, G_NOT}};
        bool caught = false;
        for (uint32_t i = 0; i < 60 && !caught; i++) {
            bool holds = true;
            CN_CHECK(relation_holds(bench.conn, &wrong, case_seed(seed, graph, i), &holds));
            caught = !holds;
        }
        CN_CHECK(caught);
        CN_CHECK(bench_close(&bench));
    }
}
