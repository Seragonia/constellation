/* GraphQL front end internals: the document tree in the compile arena, the parser automaton, the schema and the
 * lowering. */
#ifndef CN_GQL_INTERNAL_H
#define CN_GQL_INTERNAL_H

#include "graphql.h"

#include "bt.h"
#include "val.h"

/* Punctuation tokens of the scan table; keywords are contextual names, never reserved. */
enum gql_punct : uint16_t {
    GQL_P_BANG = LANG_TOK_PUNCT,
    GQL_P_DOLLAR,
    GQL_P_AMP,
    GQL_P_LPAREN,
    GQL_P_RPAREN,
    GQL_P_SPREAD,
    GQL_P_COLON,
    GQL_P_EQUALS,
    GQL_P_AT,
    GQL_P_LBRACKET,
    GQL_P_RBRACKET,
    GQL_P_LBRACE,
    GQL_P_PIPE,
    GQL_P_RBRACE,
    GQL_P_MINUS
};
enum gql_keyword : uint16_t {
    GQL_K_DIRECTIVE = LANG_TOK_KEYWORD,
    GQL_K_ENUM,
    GQL_K_EXTEND,
    GQL_K_FALSE,
    GQL_K_FRAGMENT,
    GQL_K_IMPLEMENTS,
    GQL_K_INPUT,
    GQL_K_INTERFACE,
    GQL_K_MUTATION,
    GQL_K_NULL,
    GQL_K_ON,
    GQL_K_QUERY,
    GQL_K_REPEATABLE,
    GQL_K_SCALAR,
    GQL_K_SCHEMA,
    GQL_K_SUBSCRIPTION,
    GQL_K_TRUE,
    GQL_K_TYPE,
    GQL_K_UNION
};
enum : uint32_t { GQL_KEYWORD_COUNT = 19, GQL_PUNCT_COUNT = 15 };
extern const struct lang_keyword gql_keywords[GQL_KEYWORD_COUNT];
extern const struct lang_punct gql_puncts[GQL_PUNCT_COUNT];
/* The scan table as a constant initializer, for gql_scan_table and the front end object. */
#define GQL_SCAN_TABLE                                                                                                 \
    {.keywords = gql_keywords,                                                                                         \
     .keyword_count = GQL_KEYWORD_COUNT,                                                                               \
     .flags = LANG_SCAN_COMMENT_HASH | LANG_SCAN_QUOTE_DOUBLE | LANG_SCAN_QUOTE_TRIPLE | LANG_SCAN_ESCAPE_GRAPHQL |    \
              LANG_SCAN_NO_DOUBLED_QUOTE | LANG_SCAN_SPACE_GRAPHQL | LANG_SCAN_BOM | LANG_SCAN_BLANK_LINE_END |        \
              LANG_SCAN_NUMBER_GRAPHQL,                                                                                \
     .puncts = gql_puncts,                                                                                             \
     .punct_count = GQL_PUNCT_COUNT,                                                                                   \
     .ident_class = LANG_IDENT_ASCII}
extern const struct lang_scan_table gql_scan_table;

enum gql_kind : uint8_t {
    GQL_DOCUMENT = 1,
    GQL_OPERATION,
    GQL_VARIABLE_DEFINITION,
    GQL_SELECTION_SET,
    GQL_FIELD,
    GQL_ARGUMENT,
    GQL_FRAGMENT_SPREAD,
    GQL_INLINE_FRAGMENT,
    GQL_FRAGMENT_DEFINITION,
    GQL_DIRECTIVE,
    GQL_NAMED_TYPE,
    GQL_LIST_TYPE,
    GQL_VARIABLE,
    GQL_INT,
    GQL_FLOAT,
    GQL_STRING,
    GQL_BOOLEAN,
    GQL_NULL,
    GQL_ENUM,
    GQL_LIST,
    GQL_OBJECT,
    GQL_OBJECT_FIELD,
    /* A scalar leaf of a variable's value, read from the parameter when the statement runs: mark is the value's tag,
     * aux.offset is the list of steps from the parameter (name records and GQL_STEP_INDEX positions), aux.len is the
     * parameter index, name holds a short string's bytes, and child_count is an integer's value. */
    GQL_BOUND,
    /* Type system: every kind from here on is a constant context. */
    GQL_SCHEMA,
    GQL_ROOT_OPERATION,
    GQL_SCALAR_TYPE,
    GQL_OBJECT_TYPE,
    GQL_INTERFACE_TYPE,
    GQL_UNION_TYPE,
    GQL_ENUM_TYPE,
    GQL_INPUT_TYPE,
    GQL_FIELD_DEFINITION,
    GQL_INPUT_VALUE,
    GQL_ENUM_VALUE,
    GQL_DIRECTIVE_DEFINITION,
    GQL_DIRECTIVE_LOCATION
};

/* gql_node.flags; the operation type is in the low two bits of an operation or root operation. */
enum : uint8_t {
    GQL_OP_QUERY = 1,
    GQL_OP_MUTATION = 2,
    GQL_OP_SUBSCRIPTION = 3,
    GQL_OP_MASK = 3,
    GQL_F_TRUE = 4,       /* boolean value */
    GQL_F_NON_NULL = 8,   /* named or list type */
    GQL_F_EXTENSION = 16, /* type system extension */
    GQL_F_REPEATABLE = 32,
    GQL_F_SHORTHAND = 64, /* query written as a bare selection set */
    GQL_F_DESCRIBED = 128 /* aux holds a description string token */
};

struct gql_span {
    uint64_t offset, len;
};
/* A span marked with this bit in len names arena bytes at offset instead of the text, such as a key of a variable's
 * value; with LOB too, it names the arena copy of a temp large value's locator. */
enum : uint64_t {
    GQL_SPAN_ARENA = 1ULL << 63,
    GQL_SPAN_LOB = 1ULL << 62,
    GQL_SPAN_FLAGS = GQL_SPAN_ARENA | GQL_SPAN_LOB,
    GQL_STEP_INDEX = 1ULL << 63
};

/* 96 bytes in arena pages, children in source order, through first, last and next. */
struct gql_node {
    uint8_t kind;
    uint8_t flags;
    uint8_t phase;    /* parser state of an open node */
    uint8_t is_const; /* values below may hold no variable */
    uint32_t mark;    /* low 32 bits of child_count when the current bracketed list opened */
    uint64_t child_count;
    uint64_t offset;      /* first byte */
    struct gql_span name; /* the name, or a value's token */
    struct gql_span aux;  /* a field's alias, or a definition's description token */
    plan_ref parent, first, last, next;
    plan_ref written; /* the variable this value took the place of, 0 for none */
};
static_assert(sizeof(struct gql_node) == 96);

cn_status gql_node_get(struct plan_arena *arena, plan_ref ref, struct gql_node *out);
cn_status gql_node_put(struct plan_arena *arena, plan_ref ref, const struct gql_node *node);

/* The parser automaton: its whole state is this record, the phases of the open nodes and the scanner, so a turn can
 * stop after any token, and an arena failure before a node's commit changes nothing. */
struct gql_parser {
    struct lang_parser *syntax;
    struct plan_arena *arena;
    plan_ref doc, top;
    plan_ref variables;   /* the parameters: name records, set by gql_operation_select */
    struct gql_span desc; /* a description waiting for its definition */
    uint64_t minus;       /* 1 + offset of a '-' waiting for its number, else 0 */
    uint64_t extend_at;   /* offset of the pending "extend" */
    bool has_desc;
    bool extend; /* "extend" read, its definition next */
    uint8_t pad[6];
};

cn_status gql_parse_open(struct gql_parser *parser, struct lang_parser *syntax, struct plan_arena *arena);
/* Runs at most max_tokens parser steps; *done is set once the document is whole. LANG_YIELD when the steps ran out. */
cn_status gql_parse_turn(struct gql_parser *parser, uint32_t max_tokens, bool *done);

/* The bytes of a span, read again from the text: the first cap bytes go to dst, and *len is the whole length. */
cn_status gql_span_text(struct lang_scanner *scanner, struct gql_span span, uint8_t *dst, uint32_t cap, uint64_t *len);
/* Whether a span spells text exactly. */
cn_status gql_span_is(struct lang_scanner *scanner, struct gql_span span, const char *text, bool *equal);
/* Sets a compile error at pos, with code and LANG_DETAIL_* or 0, in the compile phase. */
cn_status gql_error(struct run_ctx *ctx, cn_status code, uint8_t diag, uint64_t pos, const char *message);

/* The kind of the document once it is parsed: executable or type system. Mixing both is a semantic error, and a
 * subscription is refused by name. */
enum gql_doc_kind : uint8_t { GQL_DOC_EXECUTABLE = 1, GQL_DOC_TYPE_SYSTEM };
cn_status gql_doc_classify(struct gql_parser *parser, uint8_t *kind);
struct gql_names;
struct gql_source;
/* The operation to perform: the one called name, or without a name the only one; 0 without a name when there are
 * several. */
cn_status gql_operation_select(struct gql_names *names, struct gql_parser *parser, const struct base_src *name,
                               plan_ref *operation);
/* The place of the variable name among the first count of the parser's variables, count when it is not one of them. */
cn_status gql_parameter_index(struct gql_names *names, const struct gql_parser *parser, const struct gql_source *name,
                              uint64_t count, uint64_t *index);

/* The plan of a type system document: one Catalog write that stores the whole SDL text as the schema. Above the inline
 * limit, the constant is a LOB_REF head of a temp large value, counted in lobs (or dropped by the caller when lobs is
 * null). */
struct exec_lobs;
cn_status gql_schema_write(struct plan_arena *arena, const struct run_ctx *run, struct exec_lobs *lobs,
                           const struct base_src *sdl, plan_ref *root);
/* A source that reads a large value: a stored schema's copy in the database, or a temp one. */
struct gql_lob_src {
    lob_loc loc;
    buf_pool *pool;
    struct sm *map;
    uint64_t head; /* bytes of the content's LEB128 length */
};
/* CN_ERR_CORRUPT_PAGE when no length head fits the value's size. */
cn_status gql_lob_source(struct gql_lob_src *lob, struct base_src *out);

/* Names and strings of any length. A name record above the inline limit is a temp large value whose locator is the
 * record's bytes, counted in lobs (none in unit tests). */
struct gql_names {
    struct plan_arena *arena;
    struct run_ctx *run;
    struct exec_lobs *lobs;
};
/* Bytes read in pieces from a span of the text, a C string, the arena bytes of a name record or its large value. */
struct gql_source {
    uint64_t len;
    plan_ref bytes;
    struct lang_scanner *scanner;
    struct gql_span span;
    const char *text;
    const char *head;              /* read before the other bytes, counted in len */
    const char *tail;              /* read after the bytes above, counted in len */
    const struct val_items *items; /* the last key of a reader, read with val_items_read */
    lob_loc loc;
    bool is_lob;
    bool is_token;     /* span is a string token, read decoded */
    bool lower_first;  /* the first byte read lower-cased */
    bool lob_in_arena; /* loc is at bytes in the arena */
    uint8_t pad[4];
};
struct gql_source gql_source_span(struct lang_scanner *scanner, struct gql_span span);
/* src followed by tail, with its first letter lower-cased when asked. */
struct gql_source gql_source_join(const struct gql_source *src, const char *tail, bool lower_first);
/* head followed by src. */
struct gql_source gql_source_after(const char *head, const struct gql_source *src);
struct gql_source gql_source_text(const char *text);
cn_status gql_source_of(struct gql_names *names, plan_ref record, struct gql_source *out);
/* The decoded text of a string token. */
cn_status gql_source_string(struct lang_scanner *scanner, struct gql_span token, struct gql_source *out);
cn_status gql_source_read(struct gql_names *names, const struct gql_source *src, uint64_t off, uint8_t *dst,
                          uint32_t cap, uint32_t *n);
cn_status gql_name_from(struct gql_names *names, const struct gql_source *src, uint8_t kind, plan_ref *out);
cn_status gql_name_span(struct gql_names *names, struct lang_scanner *scanner, struct gql_span span, uint8_t kind,
                        plan_ref *out);
/* Whether lhs spells rhs followed by suffix (which may be null), each side with its first letter lower-cased when
 * asked. */
cn_status gql_names_match(struct gql_names *names, const struct gql_source *lhs, bool lhs_lower,
                          const struct gql_source *rhs, bool rhs_lower, const char *suffix, bool *equal);
cn_status gql_same(struct gql_names *names, const struct gql_source *lhs, const struct gql_source *rhs, bool *equal);
cn_status gql_names_equal(struct gql_names *names, plan_ref lhs, plan_ref rhs, bool *equal);
cn_status gql_record_is(struct gql_names *names, plan_ref record, const struct gql_source *src, bool *equal);
/* Whether the source is a GraphQL Name, read with its first letter lower-cased when asked. */
cn_status gql_source_is_name(struct gql_names *names, const struct gql_source *src, bool lower_first, bool *valid);
cn_status gql_const_expr(struct plan_arena *arena, const val_ref *value, plan_ref *out);
/* A STRING constant; above the inline limit, a LOB_REF head of a temp large value. */
cn_status gql_string_const(struct gql_names *names, const struct gql_source *src, plan_ref *out);
/* Writes format to out with each %s replaced by the start of the next source (either may be null). */
cn_status gql_message(struct gql_names *names, char *out, size_t cap, const char *format,
                      const struct gql_source *first, const struct gql_source *second);
cn_status gql_fail(struct gql_names *names, cn_status code, uint8_t diag, uint64_t pos, const char *format,
                   const struct gql_source *first, const struct gql_source *second);

/* The stored schema as the lowering reads it: object, interface, union, enum and scalar types with their fields and
 * mapping directives; names are name records. */
enum gql_scalar : uint8_t {
    GQL_SC_INT = 1,
    GQL_SC_FLOAT,
    GQL_SC_STRING,
    GQL_SC_BOOLEAN,
    GQL_SC_ID,
    GQL_SC_CUSTOM,
    GQL_SC_ENUM,
    GQL_SC_OBJECT,
    GQL_SC_ABSTRACT
};
enum gql_map : uint8_t { GQL_MAP_PROPERTY = 1, GQL_MAP_RELATIONSHIP, GQL_MAP_ID };
struct gql_mfield {
    plan_ref name;
    uint8_t scalar; /* what the named type is; an input field of input object type is GQL_SC_OBJECT */
    uint8_t list;
    uint8_t non_null;
    uint8_t map;
    uint8_t direction;     /* plan_direction of a relationship */
    uint8_t item_non_null; /* a list's items are non-null */
    uint8_t pad[2];
    plan_ref target;        /* the type a relationship or a field of enum, interface or union type names */
    plan_ref key;           /* plan name of the property or relationship type */
    plan_ref description;   /* name record of its description, 0 when none */
    plan_ref default_value; /* an input field's default as written in the schema, 0 when none */
    plan_ref inner;         /* a list of lists: the schema's node of its item type, itself a list type; else 0 */
    plan_ref deprecation;   /* name record of its @deprecated reason, 0 when not deprecated */
};
/* Whether two list item types of the schema have the same nesting, with own's levels non-null wherever wanted's are. */
cn_status gql_shape_fits(struct plan_arena *arena, plan_ref own, plan_ref wanted, bool *fits);
struct gql_mtype {
    plan_ref name;
    uint8_t kind; /* gql_kind of its definition */
    uint8_t is_node;
    uint8_t one_of; /* an input object type with @oneOf */
    uint8_t pad[5];
    plan_ref label; /* plan name of a node type's label; its root field is the label first letter lower-cased */
    plan_ref fields;
    uint64_t field_count;
    plan_ref members; /* an interface's implementing node types, a union's member types, an enum's values */
    uint64_t member_count;
    plan_ref interfaces; /* the interfaces an object type implements */
    uint64_t interface_count;
    plan_ref description;        /* name record, 0 when none */
    plan_ref value_descriptions; /* an enum's, one per value in member order, each 0 when none */
    plan_ref value_deprecations; /* an enum's, one per value in member order, like gql_mfield.deprecation */
    plan_ref specified_by;       /* a custom scalar's @specifiedBy url as a name record, 0 when none */
};
struct gql_model {
    plan_ref types;
    uint64_t type_count;
    plan_ref description; /* name record of the schema definition's, 0 when none */
};
/* Builds the model of a parsed type system document; schema errors are CN_ERR_SEMANTIC at the definition. */
cn_status gql_model_build(struct gql_names *names, struct gql_parser *sdl, struct gql_model *out);
/* What a schema must keep to be stored: names given once and free of the generated ones, directives that exist, the
 * interfaces of an interface implemented too. */
cn_status gql_model_check(struct gql_names *names, struct gql_parser *sdl, const struct gql_model *model);
/* The type named by src, or 0 when there is none. */
cn_status gql_model_type(struct gql_names *names, const struct gql_model *model, const struct gql_source *src,
                         plan_ref *out);

/* Document-wide validation, one node per step: variables defined and used, fragments used. */
struct gql_check {
    plan_ref next, operation, stack, visited, used_variables, used_fragments;
    bool started;
    uint8_t pad[7];
};
cn_status gql_check_step(struct gql_names *names, struct gql_parser *query, struct gql_check *check, bool *done);
/* The fragment definition named name, or 0 when there is none. */
cn_status gql_fragment_named(struct gql_names *names, struct gql_parser *query, struct gql_span name, plan_ref *out);
/* The definition of the variable named name in the operation, or 0 when none. */
cn_status gql_variable_definition(struct gql_names *names, struct gql_parser *query, plan_ref operation,
                                  struct gql_span name, plan_ref *out);
/* Whether two fields have the same arguments, with values written alike. */
cn_status gql_same_arguments(struct gql_names *names, struct gql_parser *query, plan_ref lhs_field, plan_ref rhs_field,
                             bool *same);

/* Introspection: the schema described as constant tables, one per object kind, built one type per step on first use.
 * Rows: SCHEMA (description, queryType, mutationType, subscriptionType); TYPE (id, kind, name, description, ofType,
 * specifiedByURL, interfaces, possibleTypes, isOneOf); FIELD (owner, id, name, description, type, isDeprecated,
 * deprecationReason); INPUT (owner, name, description, type, defaultValue, isDeprecated, deprecationReason, id); ENUM
 * (owner, name, description, isDeprecated, deprecationReason, id); DIRECTIVE (id, name, description, locations,
 * isRepeatable), whose arguments are the INPUT rows that it owns. */
enum gql_intro_kind : uint8_t {
    GQL_IN_SCHEMA = 1,
    GQL_IN_TYPE,
    GQL_IN_FIELD,
    GQL_IN_INPUT,
    GQL_IN_ENUM,
    GQL_IN_DIRECTIVE,
    GQL_IN_KINDS = GQL_IN_DIRECTIVE
};
struct gql_intro {
    plan_ref rows[GQL_IN_KINDS + 1];
    plan_ref names; /* every named type and its id */
    uint64_t next_id, query_id, mutation_id, step;
    bool built;
    uint8_t pad[7];
};
/* How an introspection field is read: a column of the row, or rows of another table linked by a column. */
enum gql_intro_link : uint8_t { GQL_LINK_NONE = 0, GQL_LINK_OWNER, GQL_LINK_ID, GQL_LINK_IN, GQL_LINK_ALL };
struct gql_intro_field {
    const char *name;
    uint8_t col;    /* the column read, or the parent column the link compares */
    uint8_t link;   /* gql_intro_link */
    uint8_t target; /* the linked table's gql_intro_kind */
    uint8_t list;
    uint8_t non_null;
    uint8_t pad[3];
};
struct gql_lower;
/* One step of the build; built is set once every table is whole. */
cn_status gql_intro_step(struct gql_lower *lower);
/* CN_ERR_SEMANTIC when a type of the model has the name of a built-in or generated one. */
cn_status gql_intro_check(struct gql_names *names, const struct gql_model *model);
/* The field named name of an introspection object, or null. */
const struct gql_intro_field *gql_intro_field(uint8_t kind, struct gql_names *names, const struct gql_source *name,
                                              cn_status *status);
uint32_t gql_intro_width(uint8_t kind);
/* A column that is never null in a row of kind, whose value makes its object present. */
uint32_t gql_intro_present(uint8_t kind);
enum : uint32_t { GQL_INTRO_TYPE_KIND = 1, GQL_INTRO_TYPE_NAME = 2 }; /* columns of a TYPE row */
/* Values over the rows of one table. */
cn_status gql_intro_values(struct gql_lower *lower, uint8_t kind, plan_ref *out);
/* The name of the introspection type whose objects are the rows of kind. */
const char *gql_intro_name(uint8_t kind);

/* Lowers the chosen operation over the model into a ConstructTree plan; resumable, with LANG_YIELD when the budget runs
 * out. */
struct gql_lower {
    struct gql_names names;
    struct gql_check check;
    struct gql_intro intro;
    struct gql_model model;
    struct gql_parser *query;
    struct binder *binder;
    plan_ref operation;
    uint64_t graph;  /* the statement's bound graph: the instance every data record reads and writes */
    plan_ref frames; /* the stack of open selection sets */
    plan_ref root;   /* the finished plan */
    /* Parameter values, null at prepare: a variable of input object type is then left for the compile of the
     * execute. */
    cn_status (*param)(void *param_ctx, uint32_t index, val_ref *out);
    void *param_ctx;
    /* Which parameters the execute binds, or null when that is not known: an unbound variable then takes its
     * default. */
    const struct lang_param_types *params;
    bool checked;
    bool deferred;    /* a variable's value was needed and param is null */
    bool value_keyed; /* the plan holds the shape of a variable's value */
    uint8_t pad[5];
};
cn_status gql_lower_open(struct gql_lower *lower, const struct gql_names *names, struct gql_parser *query,
                         struct binder *binder, const struct gql_model *model, plan_ref operation, uint64_t graph);
cn_status gql_lower_turn(struct gql_lower *lower, uint32_t budget, bool *done);

enum : uint32_t { GQL_GRAMMAR_COUNT = 50 };
extern const struct lang_production gql_grammar[GQL_GRAMMAR_COUNT];

#endif
