# Parser and binder

## Responsibilities

- Turn the statement text of each language into a syntax tree, then into a validated logical plan, in bounded memory and without using the C stack for anything that follows the input's depth.
- Share one scanner core, one expression parser, one scope table, one function registry and one error format across languages.
- Raise every compile-time error before any row is read, with the type, phase and detail that the language's suite expects.

## Compile arena

- Syntax-tree nodes, plan nodes, stage descriptors, sub-plan frames and operator control blocks live in a paged arena: pages of `PS` bytes in the temp file, fixed through the buffer manager. A node is addressed by a 64-bit arena reference: `page index × PS + offset in the page`, where the page index counts the arena's pages in allocation order. The arena takes whole extents with `tmp_pages_alloc` and uses all 16 pages; its directory is a radix tree of index pages in the arena itself, holding the 8-byte first-page id of each extent, since the 256-byte arena handle has no room for a `pc_array`. Every arena page is a `TEMP_DATA` page whose header tree field holds the low 32 bits of the arena id and whose last 8 bytes hold the whole id; the arena checks the type and the whole id on every pin, since buf checks only the checksum and page id of temp pages. The reference width and the directory put no limit on the arena below 2^64 bytes; the temp limit is the only bound.
- At most 8 arena pages are pinned at once (`PLAN_PIN_MAX`), which leaves 4 of the task's 12 frames for the pc, tmp and store calls made while they are pinned. None is pinned at the end of a turn: every compile state that survives a turn holds references, never pointers. Arena pages are buffer frames counted in the task's pin budget, not grant slabs. The compile window is 2 slabs of the grant. One is for the scanner's source window, the lookahead tokens and the parser and binder state. The other is for the staging buffer of a name or literal being scanned, the distance rows of the diagnostics and the regex compiler's work area. On `CN_ERR_NO_FRAME`, the arena unpins everything and the step restarts from its references.
- Every stack that follows input depth (expression nesting, list and map literals, parenthesized patterns, subqueries, the binder's scope chain, tree walks) is a `pc_stack` in the arena. There is no recursion and no depth limit: 100,000 nested parentheses use about 3.2 MiB of arena pages, most of them on disk.
- Flat chains (`AND`, `OR`, `+`, `UNION`, repeated clauses, long argument lists) are not nesting: they are loops that build n-ary nodes. Non-associative or order-sensitive chains (`-`, float `+`) keep their order.
- A literal whose encoding could pass 1,000 bytes (a string above 984 bytes, `LANG_TEXT_INLINE_MAX`, in every front end; a list or map) is written to a temp large value while it is scanned; the node holds the reference. An identifier longer than 1,000 bytes is handled the same way: it is scanned into a temp large value, compared and interned by streaming, and never copied whole into a node.
- Every reference and every source position that crosses an interface is 64-bit. Parser outputs are `plan_ref`, and binder positions are `uint64_t` byte offsets.
- `cn_prepare` copies the caller's text into the statement's memory, in pieces of 32 KiB. With the chunked prepare calls (20-c-api.md), a long text goes to a temp stream as it arrives, so a statement of any size is compiled without anyone holding it whole. Both forms reach `lang_compile_open` as one `base_src` (conventions.md). The scanner reads either through a one-page window and never asks for the text whole. The CLI reads script files block by block and uses the chunked calls above 64 KiB.
- The arena belongs to one prepare or one execution and is closed with it. Between executions a prepared statement keeps its text and a copy of the arena pages of its last plan (Plan cache, below).

## Scanner

One scanner core handles UTF-8 validation, source positions, white space, numbers, string escapes, and identifier classes. Positions are byte offsets only; a message that names a line counts newlines from the start of the text on the error path. Identifier classes (XID_Start, XID_Continue), White_Space and simple case folding come from code-point tables that a project tool generates from the Unicode Character Database files and that are compiled into `base`; no Unicode library is linked. A language supplies a table: its identifier class (XID for openCypher and GQL; SPARQL's `PN_CHARS` ranges; GraphQL's ASCII names; the `Gremlin.g4` identifier rule), whether keywords match case-insensitively (all but GraphQL and Gremlin), keywords and whether each is reserved, quote and comment styles, number forms, parameter sigils, operator spellings, and mode switches (SPARQL `<` as IRI opener or operator; Gremlin's chained calls).

SPARQL `\u` and `\U` escapes outside IRIs and strings are replaced before tokens are formed, as SPARQL 1.1 §19.2 requires. The scanner keeps a sorted list of replaced spans in the arena, so every error position is a byte offset in the original text. In string literals, the scanner combines adjacent `\uXXXX` high and low surrogate escapes into one scalar. Only GraphQL accepts `\u{…}`.

Tokens are produced on demand with one token of lookahead. A bounded scan decides whether `(` starts a pattern or an expression in Cypher and GQL. It runs once from the first undecided `(` to its matching `)`, keeping the open parentheses it passes on a `pc_stack`. At each `)` it reads at most two more tokens. An edge or a path group beginning with `((` continues a pattern. The scanner records each decision in a `pc_array` indexed by parenthesis ordinal. Every `(` inside is decided by the same scan, so the decisions cost time linear in the text.

Number rules shared by all languages: the scanner returns a number token that holds its byte offset, its length and flags (radix, fraction present, exponent present), with no range check and no conversion. The binder reads the digits again through the source window, so a literal of any length is scanned and converted with a fixed buffer. A unary minus applied directly to an integer literal is folded into it before the range check: `-9223372036854775808` and `-0x8000000000000000` are valid, and `-(9223372036854775808)` is `IntegerOverflow`. The binder applies the language's rule to that token. openCypher and GQL convert to int64, so both ends of the int64 range are valid in decimal, hexadecimal and octal, and a literal beyond them is a compile error. SPARQL converts an `xsd:integer` literal to int64 when it fits, and otherwise to an RDF literal of datatype `xsd:integer` that holds its canonical digits. It converts an `xsd:decimal` literal of any length to the decimal of 06-model.md, whose 64-bit scale holds any fraction a statement can carry (a literal that needs a scale beyond `2^63 − 1` fails with `CN_ERR_ARGUMENT`). A float literal out of range is a compile error in every language. Text to float follows 06-model.md.

## Parsers

Hand-written. Clause and statement level: one function per production, written as loops with an explicit state where productions nest (subqueries, parenthesized path patterns). Expression level: one precedence-climbing loop driven by the language's operator table, with its operand and operator stacks in the arena.

| Language | Grammar source | Parser files own |
|---|---|---|
| openCypher | `grammar/openCypher.bnf` at 677cbaf, with the corrections of 15-opencypher.md | Clauses, patterns, the Cypher operator table |
| GQL | openGQL's `GQL.g4` and samples and the openGQL TCK | The openCypher parser in its GQL mode, with programs, session, transaction and catalog commands in `src/lang/gql` |
| Gremlin | `Gremlin.g4` of TinkerPop 3.8.3 (text form only) | Step chains, predicates, the Gremlin literal forms |
| SPARQL | SPARQL 1.1 grammar | Query and update forms, property paths, the term scanner mode |
| GraphQL | September 2026 edition | Documents, SDL, the type system |

The pattern syntax tree (node patterns, relationship patterns, quantifiers, label expressions, path prefixes) is one structure shared by openCypher and GQL.

lang core reaches a front end only through its `struct lang_frontend`. `src/lang/frontends.c` lists the built front ends. `lang_frontend_find` returns null for a language whose front end is not built, and `lang_compile_open` then fails with `CN_ERR_UNSUPPORTED` naming the language. A front end's `step` parses and binds in bounded turns, returns `LANG_YIELD` when its turn budget is used, and keeps its own state in `state_bytes` of the compile window (at most `LANG_FRONTEND_STATE_MAX`) and everything deeper in arena `pc_stack`s. Each front end ships one runtime error table of `struct lang_error_map`, sorted by engine detail (`enum exec_detail`, 10-operators.md), from detail to `cn_status`, language code and message. A detail with no row keeps the engine's code and message and an empty language code. An unbound parameter names itself as the error's offending name. A syntax error names the token it stopped at (its first 64 bytes) and suggests the language's keywords within the binder's edit distance of it. When neither the raising layer nor the row wrote a message, the api gives the detail's plain English sentence (`detail_text` in `src/api/api_stmt.c`), so no runtime error reaches the host with an empty message.

A syntax error stops at the first error and reports its position, the token found, and up to 5 expected token kinds. The language's own error detail (for example `UnexpectedSyntax`, a GQLSTATUS code) is a separate field, never parsed from the message.

## Binder

One binder core with per-language rule tables.

- Scope: a stack of scope entries on arena pages. An entry (40 bytes) holds the `plan_ref` of its name record, the entry below it, the entry it shadows, its ordinal, and a `declared_at` value, where openCypher keeps the variable's kind and type. Names are looked up in an open-addressing index (a `pc_array`) by the name's SipHash-1-3 under the per-open key, with a full streamed compare when the hash matches, so a lookup takes expected O(1) time whatever the number of names in scope. Popping a scope unlinks the entries pushed since it began, in stack order. One function, `bind_resolve`, decides whether a name is bound. Aliases preserve the entity's identity and kind.
- Type inference assigns each expression a `plan_type` through `WITH`, subqueries, list comprehensions and quantifiers. This lets compile-time type errors fire on an empty graph.
- Unknown names: a label, relationship type or property key that the snapshot's dictionary lacks is not an error where the language allows it, and the plan keeps it as its name record. The operator that uses it resolves it when it opens, at its own snapshot, so a kept plan finds rows written under a name interned after compilation. For effects such a name gets the statement-local id `2^63 + n`, `n` the ordinal of the distinct unknown name, so equal names conflict and different names do not. The binder never interns: names are interned by the writes that need them, at run time.
- Checks run in a fixed order per clause, because the suites observe which error wins. For openCypher, the order is syntax, clause composition, aggregation ambiguity, variable binding and type conflicts, undefined variables, aliasing rules, argument types and counts, constant expression rules for `SKIP` and `LIMIT`, and pattern rules (15-opencypher.md gives the cases that fix this order).
- Function registry: one table for all languages. Each entry has its names per language, argument type sets, result type function, null rule, error rule and phase, determinism, side-effect flag, and its kind: scalar, aggregate with fixed state, collecting aggregate, table function, table procedure. Built-ins are static entries. Host registrations (20-c-api.md) are catalog entries loaded into the same table. Procedures carry full signatures (types, nullability, defaults, deprecated outputs, read-only flag).
- Constant folding evaluates only expressions whose errors are compile-time by the language's rules. An expression whose error must be raised at runtime is folded to a "raise at runtime" node, so folding never moves an error's phase.
- Parameters and the two binder passes: `cn_prepare` scans, parses and binds names with every parameter typed `ANY`, and raises only the errors that every parameter type would raise. `cn_execute` runs the type inference and the whole check order again with the bound parameter types before planning. A missing parameter and every error raised there have phase compile, since no row has been read. A statement with a parameter-dependent type error and an earlier-class error that prepare already raised reports the prepare error. A plan is compiled for the parameter types given, and a type change compiles a new plan. `cn_execute` builds or reuses a physical plan only for the execution's own key: the catalog version of the transaction's snapshot, the graph and the bound parameter types. If the catalog version differs, execute binds again against the snapshot's catalog before planning, so a held plan never names an index, constraint or graph instance that the snapshot does not have.
- Output: logical plan nodes plus `plan_sem`. The binder places `UniqueRels` scopes and marks each write's `row_order`.

## Diagnostics

A refused statement returns, besides the position and the language's detail code, a kind (syntax, unknown name, type, arguments, unsupported, not allowed), the offending name, and up to 3 closest valid names. Candidates are names of the same kind: variables in scope, the snapshot catalog's labels, relationship types and property keys where the language makes an unknown one an error, functions and procedures of the registry. Suggestions are looked for only when the offending name is at most 64 bytes. Distance is Damerau-Levenshtein over code points of the names after Unicode simple case folding (base tables); a candidate whose length differs by more than `max(1, length / 3)` code points is skipped before any distance is computed, and the table is computed in that band, so one candidate costs at most 64 × 43 cells. Ties go to the smaller original name in byte order, so the same statement and catalog give the same suggestions. The catalog is read in bounded compile turns, only on the error path, so a valid statement pays nothing. Each name is kept in the error as its longest prefix of at most 64 bytes that ends on a character boundary. A syntax error lists the first 5 expected token kinds in the language's token-kind order.

## Read-only statements and templates

- A statement is read-only when `plan_readonly` holds for its plan (12-plan.md, invariant 4). File reads stay under the database's file-access setting (23-security.md), except on a restricted connection.
- A *restricted connection* (`CN_CONN_READ_ONLY` or `CN_CONN_TEMPLATES_ONLY`) gives no file access to the statements it prepares itself: a path in `LOAD CSV`, `COPY` or SPARQL `LOAD` fails with `CN_ERR_NOT_ALLOWED` when the statement opens it, whatever the database's `file_access` setting. A template keeps the database's setting, since the host wrote its text. Bound host sources and sinks are not files, so they stay allowed. Gremlin `io()` is refused at compile on every connection.
- On a connection restricted to read-only (`cn_conn_restrict`, 20-c-api.md), prepare refuses any other statement with `CN_ERR_NOT_ALLOWED` at the clause that writes, and transactions are read-only.
- A template is a named, parameterized statement that the host registers per open database (`cn_template_add`). Registration compiles it once and refuses it unless it is read-only. Its text is kept in a paged list on temp pages. `cn_template_prepare` compiles it like `cn_prepare` and checks read-only again. On a connection restricted to templates, only `cn_template_prepare` prepares. A name already registered is refused with `CN_ERR_ARGUMENT`, and templates stay until the database closes. A name is UTF-8 of any length, found by its SipHash in a paged index with a full compare.

## Grammar export

`cn_grammar_export` returns, as an ordinary result, one row per production of a language's grammar in W3C EBNF, from the production table embedded in the library, then one row per label, relationship type and property key visible at the connection's snapshot, in name byte order, each written as the language quotes a name that is not a plain identifier, so any catalog size streams. It helps a host that constrains a model's decoding avoid malformed statements; it does not promise that a statement binds or means what was intended.

The rows are `(kind, name, text)`. The productions come first in table order, with kind `production` and text `name ::= body`. Then come the labels, the relationship types and the property keys, with kind `label`, `type` or `property`, each kind in name byte order; the reserved `@id` key is one of them. The text of a name the language cannot spell, such as a SPARQL IRI with a space or a backtick, is null (`u_api_grammar_export`). The export runs as the read procedure `db.grammar(language)`, which openCypher and GQL statements may also call, so a templates-only connection is refused as `cn_prepare` refuses it. A value that is no `CN_LANG_*` is `CN_ERR_ARGUMENT`; a language whose front end is not built is `CN_ERR_UNSUPPORTED`.

The production tables of GQL, Gremlin, SPARQL and GraphQL are written from their parsers, and tests check each parser against its table (`c_gql_grammar_cov`, `c_sparql_grammar_cov`). openCypher has no table, so its export has no production row; `c_cypher_tck_parse` and `u_cypher_parse` check its parser. The SPARQL and GraphQL tables use production names written for this project and copy no specification text. The GQL table uses the production names of the openGQL grammar and copies no rule text.

## Regular expressions

There is one matcher, supporting openCypher `=~`, Gremlin `TextP.regex` (the Java `java.util.regex` syntax) and SPARQL `REGEX` (the XPath syntax); one pattern compiler serves both dialects (`src/exec/exec_regex_parse.c`, `src/exec/exec_regex_vm.c`). The pattern is compiled into a program that lives in one slab of the statement's grant, and in `pc_array`s on temp pages when it outgrows the slab, so a program can be larger than the grant. A statement keeps the last 4 programs it compiled, one set for each worker, so a pattern is compiled once for all the rows it is matched with: a program is found by its dialect, pattern and flags, takes a slab of the statement's grant, and is kept only while the grant has one and the pattern is at most 4,096 bytes.

- A pattern that uses only regular constructs (literals, classes including Unicode property classes, anchors, alternation, groups, greedy and reluctant quantifiers, flags) runs as a simulation of the automaton, in time linear in pattern size times input size. The lists of active states are in the same slab, or in `pc_array`s when the pattern has more states than the slab holds. There is no state cap.
- A pattern that uses a construct outside the regular languages (back-references, look-ahead and look-behind, possessive quantifiers, atomic groups) runs on a backtracking matcher, whose stack is in the slab and then in a `pc_array`. Its memory is bounded; its time can be exponential, and it checks cancellation every 4,096 steps.
- The input is read through a `val_reader`, so a subject of any length is matched in pieces.
- Both matchers implement full-match and search semantics as the calling language requires. No construct of either dialect is refused. A construct that neither dialect defines is a syntax error that names it.

## Plan cache

- Each prepared statement keeps the plan of its last compile, as copies of the arena's pages in the statement's own memory, grown one slab at a time and given up when the grant cannot grow. No plan is shared between statements. An execution loads the kept plan when the catalog version, the graph and the vector of parameter types are those of the compile (and, for a `value_keyed` plan, the hash of the parameter values). A GQL statement compiles again when its session has set a graph. The execution then runs `opt_fresh_step` over the plan, and compiles again when a count moved or an unknown name now has an id.
- The check is skipped when the execution's snapshot is the one of the plan's last check and its transaction has written nothing, since no count can differ then. Inside a transaction that has written, every check walks the versions it wrote, so the checks of one statement run at its 1st, 2nd, 4th, 8th ... execution: a plan with stale counts is slower, never wrong.
- A transaction that changed the catalog compiles every statement and keeps nothing, and a plan with a literal above 1,000 bytes is never kept.

## Interface

```c
/* lang.h — layer 13. Runs as a compile task on a worker. */
/* Language ids are the public constants CN_LANG_OPENCYPHER = 1, CN_LANG_GQL, CN_LANG_GREMLIN, CN_LANG_SPARQL, CN_LANG_GRAPHQL (uint32_t). */
typedef uint32_t cn_lang;
#define CN_LANG_OPENCYPHER 1u
#define CN_LANG_GQL        2u
#define CN_LANG_GREMLIN    4u
#define CN_LANG_SPARQL     5u
#define CN_LANG_GRAPHQL    6u

struct lang_compile;
struct exec_ctx;
/* The parameters an execute binds, with their plan_type tag masks; nullptr at prepare, where every parameter
 * is ANY and none is known to be present. A procedure called without parentheses takes the parameters named after its
 * arguments. */
struct lang_param {
    uint32_t types;
};
struct lang_param_types { /* parameter i is pages[i / per_page][i % per_page] */
    const struct lang_param *const *pages;
    uint32_t n;
    uint32_t per_page;
};
struct func_entry;
struct exec_funcs;
struct val_sink;

cn_status lang_compile_step(struct lang_compile *c, bool *done);   /* one bounded turn: scan, parse, bind, validate; an inner piece that used its turn returns a lang-private status that becomes done = false and never leaves lang */
cn_status lang_compile_open(struct lang_compile *c, struct exec_ctx *, cn_lang lang, const struct base_src *text,
                            const struct lang_param_types *params);
plan_ref  lang_compile_result(struct lang_compile *c);
void      lang_compile_close(struct lang_compile *c); /* a failed open holds nothing; closing again does nothing */

/* lang-private: the step used its turn budget; lang_compile_step turns it into done = false and never returns it. */
#define LANG_YIELD 990u
enum : uint32_t { LANG_FRONTEND_STATE_MAX = 4096 };

enum lang_ident_class : uint8_t { LANG_IDENT_XID = 1, LANG_IDENT_SPARQL_PN, LANG_IDENT_ASCII, LANG_IDENT_GREMLIN };

/* lang_scan_table.flags */
enum : uint32_t {
    LANG_SCAN_KEYWORDS_FOLD = 1u << 0,   /* keywords match case-insensitively */
    LANG_SCAN_NAMES_FOLD = 1u << 1,      /* unquoted names fold (SQL) */
    LANG_SCAN_ESCAPE_PREPASS = 1u << 2,  /* SPARQL \u and \U before tokens */
    LANG_SCAN_IRI_MODE = 1u << 3,        /* '<' may open an IRI */
    LANG_SCAN_PAREN_DECIDE = 1u << 4,    /* pattern-or-expression scan-ahead */
    LANG_SCAN_COMMENT_SLASH = 1u << 5,   /* // and slash-star */
    LANG_SCAN_COMMENT_DASH = 1u << 6,    /* -- */
    LANG_SCAN_COMMENT_HASH = 1u << 7,    /* # */
    LANG_SCAN_QUOTE_SINGLE = 1u << 8,
    LANG_SCAN_QUOTE_DOUBLE = 1u << 9,
    LANG_SCAN_QUOTE_TRIPLE = 1u << 10,
    LANG_SCAN_QUOTE_BACKTICK = 1u << 11,
    LANG_SCAN_NUMBER_HEX = 1u << 12,
    LANG_SCAN_NUMBER_OCTAL_0O = 1u << 13,
    LANG_SCAN_NUMBER_UNDERSCORE = 1u << 14,
    LANG_SCAN_NUMBER_SUFFIX = 1u << 15,  /* Gremlin type suffixes, openCypher f/d */
    LANG_SCAN_NUMBER_WORDS = 1u << 16,   /* INF, INFINITY, NAN */
    LANG_SCAN_PARAM_DOLLAR = 1u << 17,
    LANG_SCAN_PARAM_COLON = 1u << 18,
    LANG_SCAN_VAR_QUESTION = 1u << 19,   /* SPARQL ?x and $x */
    LANG_SCAN_BLANK_LINE_END = 1u << 20, /* CLI: a blank line ends a statement */
    LANG_SCAN_NUMBER_OCTAL_0 = 1u << 21, /* C-style 017; a leading 0 is then never an error */
    LANG_SCAN_ESCAPE_JAVA = 1u << 22,    /* \b \t \n \f \r \" \' \\, octal \377, \uuuu1234, backslash-newline joins; no \U */
    LANG_SCAN_SPACE_PLAIN = 1u << 23,    /* white space is [ \t\r\n\f] only */
    LANG_SCAN_NO_DOUBLED_QUOTE = 1u << 24, /* a doubled string quote is not an escape (backtick names keep it) */
    LANG_SCAN_ESCAPE_GRAPHQL = 1u << 25, /* \/ and \u{...}, surrogate pairs; triple-quoted block strings */
    LANG_SCAN_SPACE_GRAPHQL = 1u << 26,  /* white space is tab, space, LF, CR and the insignificant comma */
    LANG_SCAN_BOM = 1u << 27,            /* a U+FEFF at the start of the text is skipped */
    LANG_SCAN_GQL_FORMS = 1u << 28,      /* 0x and 0o in lower case only; \U takes six hex digits */
    LANG_SCAN_NUMBER_GRAPHQL = 1u << 29, /* an integer part with no leading zero, and no '.' after a number */
};

struct lang_keyword {
    const char *text;   /* upper case when LANG_SCAN_KEYWORDS_FOLD */
    uint16_t token;
    uint8_t reserved;   /* 1: never a name unless quoted */
    uint8_t pad;
};

struct lang_punct {
    const char *text;
    uint16_t kind; /* at least LANG_TOK_PUNCT */
};

struct lang_scan_table {
    const struct lang_keyword *keywords; /* sorted by text */
    uint32_t keyword_count;
    uint32_t flags;
    const struct lang_punct *puncts;     /* longest first */
    uint32_t punct_count;
    uint8_t ident_class;
    uint8_t pad[3];
};

struct lang_op {
    uint16_t token;
    uint8_t arity;       /* 1 prefix, 2 infix, 3 postfix */
    uint8_t precedence;  /* higher binds tighter */
    uint8_t chain;       /* 1: a flat chain built as one n-ary node */
    uint8_t pad[3];
};

struct lang_optable {
    const struct lang_op *ops;
    uint32_t count;
    uint32_t pad;
};

/* One row of a front end's runtime error table; rows sorted by (detail, func), each pair unique. */
struct lang_error_map {
    uint32_t detail;            /* enum exec_detail */
    cn_status code;
    const char *func;           /* registry function or step name; "" for any */
    const char *language_code;  /* at most 63 bytes; "" for none */
    const char *message;        /* replaces the engine's message when not null; %1..%3 take the strings the raising
                                 * function stored in the error */
};

/* One production of the exported grammar, with the inputs c_<lang>_grammar_cov runs. */
struct lang_production {
    const char *name;
    const char *ebnf;
    const char *accepted;
    const char *rejected;
    const char *source;
};

struct lang_frontend {
    cn_lang lang;
    uint32_t state_bytes;                                 /* at most LANG_FRONTEND_STATE_MAX */
    const char *name;                                     /* the CLI's --language value */
    struct lang_scan_table scan;
    struct lang_optable ops;
    struct plan_sem sem;                                  /* defaults copied into each plan */
    cn_status (*step)(struct lang_compile *c, bool *done); /* parse and bind, resumable; LANG_YIELD at budget */
    void (*close)(struct lang_compile *c); /* frees what step holds; called once by lang_compile_close, also after an
                                              abandoned or failed compile, on a state that may be all zero; may be null */
    cn_status (*quote_name)(const struct base_src *name, struct val_sink *out); /* grammar export */
    const struct lang_error_map *errors;
    uint32_t error_count;
    uint32_t production_count;
    const struct lang_production *grammar;
    const char *(*status_code)(cn_status code); /* the language code of an error that no row names, such as a GQLSTATUS;
                                                   may be null */
};

/* Null when the language's front end is not built. Any thread. */
const struct lang_frontend *lang_frontend_find(cn_lang lang);

/* The compile's parts, for its front end only, valid during step. */
struct lang_scanner *lang_compile_scanner(struct lang_compile *c);
struct lang_parser  *lang_compile_parser(struct lang_compile *c);
struct binder       *lang_compile_binder(struct lang_compile *c);
struct plan_arena   *lang_compile_arena(struct lang_compile *c);
void                *lang_compile_state(struct lang_compile *c);   /* state_bytes, zeroed at open, kept across turns */
cn_status            lang_compile_set_result(struct lang_compile *c, plan_ref root, const struct plan_sem *sem);
void                 lang_compile_defer(struct lang_compile *c);          /* needs parameter values: compile at execute */
/* The parameter names, plan_name records in the order of the indexes PLAN_EXPR_PARAM carries: the front end sets
 * the list, and the api reads it after the compile to bind values by name. */
void                 lang_compile_set_params(struct lang_compile *c, plan_ref names);
plan_ref             lang_compile_params(const struct lang_compile *c);
/* The row of (detail, func) in the statement language's table, else of (detail, ""), else null. */
const struct lang_error_map *lang_error_find(const struct lang_frontend *f, uint32_t detail, const char *func);

/* Parses a registration signature, ns.name(a :: INTEGER, b = 1 :: FLOAT?) :: STRING? or :: (out :: STRING?, ...),
 * into entry: its name, argument count and types, and for a procedure its outputs. The entry's strings point into the
 * caller's text. Errors: CN_ERR_SYNTAX at the byte offset, CN_ERR_ARGUMENT for an unknown type name. */
cn_status lang_signature_parse(const struct base_src *text, struct func_entry *entry, struct base_error *err);
```

The compile driver is `src/lang/lang_compile.c`: `lang_compile_open` takes `ctx->arena` already open, seeds the binder's hash key from `ctx->seed`, sets `binder.funcs` and copies the front end's `plan_sem` into the arena; each `lang_compile_step` gives the front end `LANG_TURN_STEPS` loop steps, turns `LANG_YIELD` into `done = false`, and after the last step runs `plan_place_eager` and `plan_validate`. `struct lang_compile` is public so the caller holds it in the compile window; its fields belong to lang. `ctx->param` is set during an execute's compile and null at prepare. A front end whose plan depends on parameter values, such as GraphQL, whose variable coercion is a compile step, calls `lang_compile_defer` when it is null and ends its step: the compile is done with no plan, and the api compiles again at the first execute, so prepare never fails a valid statement for lack of values. Such a plan sets `plan_sem.value_keyed`, and the kept plan is reused only for parameter values with the same hash. A front end numbers its own compile details from `LANG_DETAIL_FRONTEND` (32). `lang_compile.graphql_operation` holds `CN_STMT_GRAPHQL_OPERATION`: `lang_compile_open` leaves it empty and the api sets it after the open (20-c-api.md). A document with several operations and no name defers at prepare and fails at the execute. `LANG_SCAN_SPACE_GRAPHQL` makes white space exactly GraphQL's (tab, space, LF, CR and the comma), and `LANG_SCAN_BOM` skips a U+FEFF at the start of the text; only GraphQL sets it, since the openCypher, SPARQL and Gremlin grammars have no byte order mark rule and U+FEFF is not white space in them.

Shared pieces used by every front end (the structures are in `src/lang/lang.h`):

```c
void      lang_scan_open(struct lang_scanner *, struct run_ctx *, struct plan_arena *, const struct base_src *text,
                         const struct lang_scan_table *);
void      lang_scan_close(struct lang_scanner *);                       /* safe zeroed */
cn_status lang_scan_next(struct lang_scanner *, struct lang_token *out);
cn_status lang_scan_skip_space(struct lang_scanner *, uint64_t *pos);  /* for a front end's own term scanner */
void      lang_scan_set_pos(struct lang_scanner *, uint64_t pos);
cn_status lang_scan_read(struct lang_scanner *, uint64_t pos, uint8_t *dst, uint32_t cap, uint32_t *n);
cn_status lang_scan_raw_pos(struct lang_scanner *, uint64_t pos, uint64_t *raw); /* offset in the original text */
cn_status lang_token_text(struct lang_scanner *, const struct lang_token *, uint8_t *dst, uint32_t cap, uint64_t *len);
cn_status lang_token_text_at(struct lang_scanner *, const struct lang_token *, uint64_t off, uint8_t *dst, uint32_t cap,
                             uint32_t *n);                     /* in order, each piece costs its own length */

enum : uint8_t { LANG_EXPR_NONE = 0, LANG_EXPR_LEAF, LANG_EXPR_OPEN, LANG_EXPR_SEPARATOR };
struct lang_expr_action { uint8_t step; uint8_t pad[7]; plan_ref ast; };
struct lang_expr_hooks {
    void *ctx;
    cn_status (*operand)(struct lang_parser *, void *ctx, struct lang_expr_action *out);
    cn_status (*postfix)(struct lang_parser *, void *ctx, plan_ref operand, struct lang_expr_action *out);
    cn_status (*item)(struct lang_parser *, void *ctx, plan_ref node, struct lang_expr_action *out);
};
void      lang_parser_open(struct lang_parser *, struct lang_scanner *, struct plan_arena *);
void      lang_parser_close(struct lang_parser *);                      /* safe zeroed */
cn_status lang_parser_peek(struct lang_parser *, const struct lang_token **out);
cn_status lang_parser_advance(struct lang_parser *);
cn_status lang_parser_error(struct lang_parser *, const char *message);
cn_status lang_ast_new(struct lang_parser *, uint16_t kind, uint16_t op, const struct lang_token *, plan_ref *out);
cn_status lang_ast_child_add(struct lang_parser *, plan_ref node, plan_ref child);
cn_status lang_expr_parse(struct lang_parser *, const struct lang_optable *, const struct lang_expr_hooks *,
                          plan_ref *ast_out);                           /* LANG_YIELD at budget; resumable */

/* A name is inline bytes up to 1,000 bytes, else a temp large value; both are compared by streaming. */
struct lang_name { uint64_t len; uint8_t is_lob; union { plan_ref inline_bytes; lob_loc lob; } u; };
cn_status bind_open(struct binder *, struct plan_arena *, struct run_ctx *, const uint8_t key[16]);
void      bind_close(struct binder *);
cn_status bind_name_new(struct binder *, const uint8_t *bytes, uint64_t len, plan_ref *out);
cn_status bind_scope_push(struct binder *), bind_scope_pop(struct binder *);
cn_status bind_resolve(struct binder *, const struct lang_name *name, bool *bound, uint64_t *declared_at);
cn_status bind_declare(struct binder *, plan_ref name, uint64_t *declared_at);
cn_status bind_func_lookup(struct binder *, cn_lang, const struct lang_name *name, uint32_t argc,
                           const struct func_entry **out, uint32_t *id);  /* CN_ERR_NOT_FOUND, no error written */
/* An operator procedure's node: params a plan_procedure_call; effects its operator's declared ones plus (GRAPH, graph) */
cn_status bind_procedure_node(struct binder *, const struct func_entry *entry, uint32_t func, plan_ref args,
                              plan_ref yields, uint64_t graph, plan_ref *out);
cn_status bind_error(struct binder *, uint32_t code, uint32_t detail, uint8_t kind, uint64_t pos, const struct lang_name *name);
cn_status bind_integer(struct lang_scanner *, const struct lang_token *, bool negative, int64_t *out);
```

The expression loop owns every stack. A hook never parses a nested expression: it returns `LANG_EXPR_OPEN` and the loop parses the items, so a list of lists of any depth needs no recursion. Forms that a postfix hook builds bind tighter than every operator of the table. `lang_signature_parse` reads the signature of a host function or procedure registration in place, so its text must be a `base_src_slice`. Argument names and types go into the `func_entry.args` that the caller lends, and argument defaults are checked and not kept.

## Data structures

| Structure | Size |
|---|---|
| Token | 32 bytes: kind and flags (4), parenthesis decision and pad (4), byte offset (8), length (8), value reference (8: name record or literal) |
| Syntax node | 40 bytes + children as arena lists of 64-bit references |
| Scope entry | 40 bytes in arena pages; the name is a separate record |
| Function entry | 96 bytes, static read-only table |
| Keyword tables | Static tables sorted by text, searched by bisection |

## Invariants

1. Compilation pins at most 8 arena pages and uses a fixed amount of C stack.
2. There is no fixed limit on statement length, clause count, nesting depth, identifier count or literal size other than the temp limit.
3. Every construct is either compiled to a plan with defined semantics or rejected with an error that names it. Nothing is parsed and ignored.
4. The same text and parameters with the same catalog and settings produce the same plan.
5. A compile-time error is raised with no row read and no transaction effect.

## Memory and spill

The compile window is 2 slabs of the statement's grant, and arena pages beyond it live in the temp file. `cn_prepare` is admitted with min 2 and want 2 slabs, since it reads no rows. Execute's `G_MIN` covers rebinding and planning. The ordering step of 14-optimizer.md keeps its state in the same arena.

## Failure modes

| Failure | Result |
|---|---|
| Syntax or semantic error | Error with position, language detail code and phase `compile` |
| Unsupported construct | `CN_ERR_UNSUPPORTED` naming the construct and the language feature id |
| Temp limit hit while compiling a huge statement | `CN_ERR_TEMP_FULL` |
| Invalid UTF-8 in the text | Syntax error at the byte offset |
| Cancelled while compiling | `CN_ERR_CANCELLED`, phase compile; checked at every turn and every 1 MiB of a token, name compare, literal copy or catalog read |
| Arena page lost, unreadable or another arena's | The page's I/O status or `CN_ERR_CORRUPT_TEMP`; the statement fails, the arena is closed |
| `CN_ERR_NO_FRAME` while pinning | Internal: unpin all, restart the step |
| Suggestion pass fails (temp, I/O, cancel) | The statement's first error is returned with no suggestions |

## Tests

- `u_lang_big_integer_token`: `9223372036854775808` is a compile error in openCypher, `-9223372036854775808` and `-0x8000000000000000` are valid, and `-(9223372036854775808)` is `IntegerOverflow`.
- `u_sparql_big_integer_token`: `SELECT (9223372036854775808 AS ?n) WHERE {}` returns that `xsd:integer`, as does a 10,000-digit literal.
- `u_lang_number_ends`: both int64 ends in decimal, hexadecimal and octal, and overflow errors.
- `u_bind_suggestions`: unknown variables one edit, one transposition and three edits from a declared name: the suggestions, their order and the letter case are the same in two runs; a name past 64 bytes gets none and is kept as its longest prefix of whole characters.
- `z_lang_parsers`: a libFuzzer target that gives any bytes to `cn_prepare` in the language that the first byte picks: the statement compiles or fails with a public status, and only the connection stays open.
- `u_lang_ambiguity_linear`: adversarial `(((…` inputs parse in time linear in their length.
- `u_lang_frontend_table`: every `CN_LANG_*` has a front end or gives `CN_ERR_UNSUPPORTED` naming it. Each `state_bytes` is within `LANG_FRONTEND_STATE_MAX`.
- `u_lang_frontend_cancel`: in each built front end, a compile abandoned after its first turn and one cancelled inside a 4 MB string token give back every slab and temp extent through the front end's `close`.
- `f_lang_frontend_sweep`: in each built front end, one statement compiled with the temp limit at each extent count up to its peak: below the peak it fails with `CN_ERR_TEMP_FULL`, at the peak it ends as without a limit, and every slab and temp extent comes back each time.
- `u_lang_error_maps`: each front end's error table is sorted, its details are unique, and every row's code is valid.
- `u_base_ucd_tables`: UTF-8 decoding, and the generated XID_Start, XID_Continue, White_Space and simple case folding tables on chosen code points: ASCII, Latin, CJK, combining marks, the plane ends and past them.
- `u_base_ucd_props`: the generated general category, script and block of chosen code points (`A`, `a`, `0`, space, unassigned U+0378, CJK U+4E00 inside its First/Last range, U+10FFFF), and the name lookups, which match scripts and blocks loosely (ignoring case, spaces, hyphens and underscores).
- `u_base_error_diag`: the error's diagnostics block keeps the name and up to 3 suggestions, cut at a whole character within 64 bytes.
- `x_base_ucd_regen`: `tools/ucd_gen.py --check` rebuilds the tables from the pinned UCD files and finds `src/base/ucd_table.h` unchanged.
- `u_lang_scan_forms`: every token form under each flag set. It covers numbers with radix, underscores, suffixes and C octal, the leading-zero rule, the escapes of each dialect, doubled quotes, comments, multi-word keywords across white space and comments, and errors at their byte offset.
- `u_lang_escape_prepass`: SPARQL escapes outside strings and IRIs become their characters, while inside them the string and IRI rules apply. An error after a replaced escape reports its offset in the original text.
- `u_lang_graphql_strings`: GraphQL `\/`, `\u{...}` with surrogate pairs, and block strings with their common indent removed.
- `u_lang_token_text_pieces`: strings with escapes, a quoted name, and GraphQL block and escaped strings, read in pieces of 1 to 5 bytes, equal the whole, also when read out of order. A string of 100,000 escapes is read in pieces that split its characters.
- `u_lang_expr_loop`: precedence, right associativity, flat chains, postfix operators, hook-built lists and properties, the token that the loop stops at, and syntax errors. Each is parsed in one turn and again at two steps per turn, with the same tree.
- `u_lang_expr_depth`: 100,000 nested parentheses across turns, a 100,000-term `OR` chain as one node, and 100,000 nested lists through the hooks.
- `u_lang_signature`: function and procedure signatures with nullable, list and default arguments. An unknown type, a missing parenthesis, a required argument after a default, too many outputs and trailing text fail at their offset.
- `u_bind_procedure_effects`: `db.analyze` binds through `bind_procedure_node` to an `Analyze` node whose `plan_procedure_call` holds its registry id, mode and graph, and whose write set is `(CATALOG, 0)` and `(GRAPH, graph)`. A scalar function is refused.
- `u_lang_columns_ops`: `lang_columns` over sources, reads and element writers: `Values`, `Scan` of nodes and of quads, `Expand` to a new and to a bound node, `Seek`, `PathSearch` with a path and bindings, `Create`, `Merge` with its mark, `Unwind`, `Load` and a procedure's yields each get their count, kind, type tags and group.
- `u_lang_columns_shapes`: the same for `Project`, `Aggregate`, `Join` (inner, semi, mark), `Union` and `Minus`, with and without a map for `Union`, `Result`, `Catalog`, `ConstructTree`, `ConstructGraph`, `Explain` and every operator that passes its input through. A map that names a column its child lacks fails, and so does an operator that only the optimizer or io makes.
- `u_lang_columns_context`: an `Argument` has an `Apply`'s arguments, a `Repeat` body's input, or an inline sub-plan's holder columns and values under a `Project`, a `Filter` and a `PathSearch`; `Merge` under an `Apply` leaves the outer row out; an argument past the outer row and a sub-plan no expression runs fail; columns already set stay; a gap is a value column; a plan whose missing values are unbound flags every column, and over quads a `PathSearch` ends at a term.
- `u_lang_columns_compile`: `lang_compile` fills the columns of a front end's plan before it validates the plan.
- `u_lang_distinct_unions`: after lowering, a `Union` flagged distinct becomes a `Distinct` over a copy without the flag, and a `UnionAll` is untouched. Nested distinct unions are both rewritten, and their parents still reach them. A second pass changes nothing.
- `u_lang_construct_distinct`: after lowering, every `ConstructGraph` sits under a keyless `Distinct`. A second pass changes nothing, and two nested `ConstructGraph` nodes are both rewritten.
- `u_lang_bound_graph`: with no transaction, the statement's bound graph is the default instance 1.
- `u_lang_compile_defer`: a front end that calls `lang_compile_defer` ends the compile as done, with no plan.
- `u_lang_error_find`: the `(detail, func)` row wins over the `(detail, "")` row, a null `func` takes the latter, and a missing detail gives null.
- `u_lang_ident_classes`: each language's identifier class, and an XID name that is refused in GraphQL and is outside `PN_CHARS` in SPARQL.
- `u_lang_scope_linear`: 100,000 distinct variables and 100,000 nested scopes bind in time linear in the text.
- `u_lang_source_window_split`: every UTF-8 sequence and escape is split across the 4 KiB window and across `cn_prepare_append` pieces. Invalid UTF-8 is reported at its exact offset.
- `x_lang_regex`: the Java dialect of the regex engine against recorded results of the JDK, with back-references and look-around (10-operators.md). `u_sec_regex_blowup`: patterns with nested quantifiers over a 1 MiB text finish in linear time.
- `u_base_ucd_case`: simple and full case mapping of ASCII, `ß` (upper-cased to `SS`), dotted capital I, title-case digraphs, Greek letters and the last code point, with the length of each mapping.
- `u_base_ucd_normalization`: the canonical class, the full canonical and compatibility decomposition (Hangul included) and the canonical composition of sample code points, with the composition exclusions.

## Lessons applied

18 (no silent fixed limits), 23, 24, 28.

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X25-parser: hand-written against Lemon for openCypher, measured on the TCK corpus: code size, parse time, peak arena pages, grammar coverage | Switch to Lemon only if it is at least 30% smaller in object code with full TCK and grammar coverage and an explicit heap stack | Hand-written |
| X25-compile memory: Create4, SNB BI, generated 20-relation joins | Compile window stays 2 slabs unless a TCK or SNB statement needs more than 10% extra compile time from paging | 2 slabs |
| X25-tz: size of the embedded zone table | Embed in full if at most 512 KiB; else page it from a system keyspace | Embedded |
