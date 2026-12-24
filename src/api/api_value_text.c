/* What a cn_value borrows that its cell does not hold: decimal digits, blank node labels and the IRIs of RDF literal
 * datatypes. Also gives those values as text. */
#include "api_stmt.h"

#include "ckpt.h"
#include "store.h"

enum : uint32_t { API_LENT_SLOTS = 256 };

enum : uint8_t { LENT_DIGITS = 1, LENT_LABEL, LENT_DATATYPE };

/* One lent text: the digits of a cell by the address of its bytes, or a label or datatype IRI by its id. */
struct api_lent {
    struct api_lent *next;
    uint64_t key;
    const uint8_t *ptr;
    uint64_t len;
    uint8_t kind;
};

struct api_big {
    struct api_big *next;
    mem_runtime *mem;
    mem_account account;
    mem_slab slab;
};

bool api_value_lent(const val_ref *value)
{
    // A long item of a large container keeps its tag with no bytes, because it is read through a lob.
    return value->tag == FMT_TAG_BLANK_NODE ||
           ((value->tag == FMT_TAG_DECIMAL || value->tag == FMT_TAG_RDF_LITERAL) && value->u.s.ptr != nullptr);
}

void api_texts_free(struct api_texts *texts, bool drop)
{
    for (struct api_big *big = texts->big; big != nullptr;) {
        struct api_big *next = big->next;
        mem_slab_put(big->mem, big->account, big->slab);
        big = next;
    }
    texts->big = nullptr;
    texts->slots = nullptr;
    if (!texts->open) return;
    if (drop) {
        mem_chunk_deinit(&texts->chunk);
        texts->open = false;
    } else {
        mem_chunk_reset(&texts->chunk);
    }
}

cn_status api_texts_alloc(struct api_run *run, struct api_texts *texts, uint64_t size, void **out)
{
    mem_runtime *mem = run->runtime->mem;
    cn_status status = CN_OK;
    if (!texts->open) {
        status = mem_chunk_init(mem, run->account, &texts->chunk);
        while (status == CN_ERR_NO_GRANT && mem_grant_grow(mem, run->account, 1))
            status = mem_chunk_init(mem, run->account, &texts->chunk);
        if (status != CN_OK) return CN_ERR_RESULT_CREDIT;
        texts->open = true;
    }
    void *big = nullptr;
    if (size > MEM_CHUNK_ALLOC_MAX) {
        CN_TRY(api_texts_alloc(run, texts, sizeof(struct api_big), &big));
        ((struct api_big *)big)->mem = mem;
        ((struct api_big *)big)->account = run->account;
    }
    for (int round = 0; round < 2; round++) {
        if (big != nullptr)
            status = mem_slab_get(mem, run->account, &((struct api_big *)big)->slab);
        else
            status = mem_chunk_alloc(&texts->chunk, (uint32_t)(size == 0 ? 1 : size), 1, out);
        if (status != CN_ERR_NO_GRANT || !mem_grant_grow(mem, run->account, 1)) break;
    }
    if (status != CN_OK) return CN_ERR_RESULT_CREDIT;
    if (big != nullptr) {
        ((struct api_big *)big)->next = texts->big;
        texts->big = big;
        *out = ((struct api_big *)big)->slab.ptr;
    }
    return CN_OK;
}

cn_status api_texts_copy(struct api_run *run, struct api_texts *texts, const uint8_t *bytes, uint32_t len,
                         const uint8_t **out)
{
    void *copy = nullptr;
    CN_TRY(api_texts_alloc(run, texts, len, &copy));
    if (len != 0) memcpy(copy, bytes, len);
    *out = copy;
    return CN_OK;
}

cn_status api_texts_table(struct api_run *run, struct api_texts *texts, uint32_t n, uint32_t size,
                          struct api_table *out)
{
    *out = (struct api_table){.per_page = MEM_CHUNK_ALLOC_MAX / size, .size = size};
    const uint32_t n_pages = (n + out->per_page - 1) / out->per_page;
    CN_TRY(api_texts_alloc(run, texts, (uint64_t)n_pages * sizeof(void *), (void **)&out->pages));
    for (uint32_t page = 0; page < n_pages; page++) {
        const uint32_t records = n - page * out->per_page < out->per_page ? n - page * out->per_page : out->per_page;
        CN_TRY(api_texts_alloc(run, texts, (uint64_t)records * size, &out->pages[page]));
        memset(out->pages[page], 0, (size_t)records * size);
    }
    return CN_OK;
}

static struct api_lent *lent_find(const struct api_texts *texts, uint8_t kind, uint64_t key)
{
    if (texts->slots == nullptr) return nullptr;
    struct api_lent *lent = texts->slots[(key ^ key >> 17) % API_LENT_SLOTS];
    while (lent != nullptr && (lent->kind != kind || lent->key != key)) lent = lent->next;
    return lent;
}

/* Keeps the len bytes at ptr as the text of kind and key. A reader's texts keep nothing. */
static cn_status lent_keep(struct api_run *run, struct api_texts *texts, bool keep, uint8_t kind, uint64_t key,
                           const uint8_t *ptr, uint64_t len)
{
    if (!keep) return CN_OK;
    void *object = nullptr;
    if (texts->slots == nullptr) {
        CN_TRY(api_texts_alloc(run, texts, API_LENT_SLOTS * sizeof *texts->slots, &object));
        texts->slots = memset(object, 0, API_LENT_SLOTS * sizeof *texts->slots);
    }
    CN_TRY(api_texts_alloc(run, texts, sizeof(struct api_lent), &object));
    struct api_lent *lent = object, **slot = &texts->slots[(key ^ key >> 17) % API_LENT_SLOTS];
    *lent = (struct api_lent){.next = *slot, .key = key, .ptr = ptr, .len = len, .kind = kind};
    *slot = lent;
    return CN_OK;
}

/* Bytes written into a buffer of known room. */
struct room_sink {
    struct val_sink base;
    uint8_t *dst;
    uint64_t len, cap;
};

static cn_status room_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct room_sink *out = (struct room_sink *)sink;
    if (n > out->cap - out->len) return CN_ERR_INTERNAL;
    memcpy(out->dst + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* Reads a term's encoding and keeps the bytes of the IRI: the tag, the LEB128 length, then the bytes, into room taken
 * once the length is known. */
struct iri_sink {
    struct val_sink base;
    struct api_run *run;
    struct api_texts *texts;
    uint8_t *dst;
    uint64_t seen, len, got;
    uint32_t shift;
    bool sized;
};

static cn_status iri_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct iri_sink *out = (struct iri_sink *)sink;
    for (uint32_t i = 0; i < n;) {
        if (out->seen == 0) {
            if (bytes[i] != FMT_TAG_IRI) return CN_ERR_CORRUPT_PAGE;
            out->seen++;
            i++;
        } else if (!out->sized) {
            if (out->shift > 63) return CN_ERR_CORRUPT_PAGE;
            out->len |= (uint64_t)(bytes[i] & 0x7F) << out->shift;
            out->shift += 7;
            out->sized = (bytes[i++] & 0x80) == 0;
            if (out->sized && out->len > UINT16_MAX) return CN_ERR_TYPE_UNREPRESENTABLE;
            if (out->sized) CN_TRY(api_texts_alloc(out->run, out->texts, out->len, (void **)&out->dst));
        } else {
            const uint32_t part = (uint32_t)(n - i < out->len - out->got ? n - i : out->len - out->got);
            if (part == 0) return CN_ERR_CORRUPT_PAGE;
            memcpy(out->dst + out->got, bytes + i, part);
            out->got += part;
            i += part;
        }
    }
    return CN_OK;
}

struct datatype_job {
    struct txn *txn;
    uint64_t id;
    struct iri_sink *sink;
};

static enum sch_turn_result datatype_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct datatype_job *job = state;
    *status = store_term_get(job->txn, 0, job->id, &job->sink->base);
    return SCH_DONE;
}

/* The IRI of datatype id, read once per vc. The dictionary entry is committed before any literal names it and never
 * changes, so a snapshot of its own reads it whatever the statement's transaction has done since. A host call reads it
 * through its statement's transaction, which sees it as well. */
static cn_status datatype_iri(struct api_value_ctx *vc, uint64_t id, const uint8_t **iri, uint16_t *len)
{
    struct api_run *run = vc->run;
    const struct api_lent *known = lent_find(&vc->texts, LENT_DATATYPE, id);
    if (known == nullptr) {
        struct txn *txn = vc->txn;
        struct iri_sink sink = {.base.write = iri_write, .run = run, .texts = &vc->texts};
        if (txn == nullptr)
            CN_TRY(
                txn_begin(ckpt_txn_mgr(run->engine->ckpt), TXN_READ_ONLY, nullptr, run->engine->busy_timeout_ms, &txn));
        struct datatype_job job = {.txn = txn, .id = id, .sink = &sink};
        cn_status status = api_vc_task(vc, datatype_turn, &job);
        if (txn != vc->txn) txn_rollback(txn);
        CN_TRY(status);
        if (!sink.sized || sink.got != sink.len) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(lent_keep(run, &vc->texts, true, LENT_DATATYPE, id, sink.dst, sink.len));
        known = lent_find(&vc->texts, LENT_DATATYPE, id);
    }
    *iri = known->ptr;
    *len = (uint16_t)known->len;
    return CN_OK;
}

cn_status api_value_lend(struct api_value_ctx *vc, struct api_texts *texts, const val_ref *value, cn_value *out)
{
    struct api_run *run = vc->run;
    const bool keep = texts == &vc->texts;
    if (value->tag == FMT_TAG_DECIMAL) {
        // The body starts with the sign byte and the scale.
        base_cursor head = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
        uint64_t scale = 0;
        if (!base_rd_u8(&head, &out->u.decimal.negative) || !base_rd_u64le(&head, &scale)) return CN_ERR_CORRUPT_PAGE;
        out->u.decimal.scale = (int64_t)scale;
        const uint64_t key = (uint64_t)(uintptr_t)value->u.s.ptr;
        const struct api_lent *known = keep ? lent_find(texts, LENT_DIGITS, key) : nullptr;
        if (known == nullptr) {
            // A limb holds 9 digits in 4 bytes.
            const uint64_t cap = value->u.s.len / 4 * 9 + 9;
            bool negative = false;
            int64_t same = 0;
            struct room_sink sink = {.base.write = room_write, .cap = cap};
            CN_TRY(api_texts_alloc(run, texts, cap, (void **)&sink.dst));
            CN_TRY(val_dec_digits(value, &negative, &same, &sink.base));
            CN_TRY(lent_keep(run, texts, keep, LENT_DIGITS, key, sink.dst, sink.len));
            out->u.decimal.digits = (const char *)sink.dst;
            out->u.decimal.digits_len = sink.len;
        } else {
            out->u.decimal.digits = (const char *)known->ptr;
            out->u.decimal.digits_len = known->len;
        }
        return CN_OK;
    }
    if (value->tag == FMT_TAG_BLANK_NODE) {
        uint64_t id = 0;
        memcpy(&id, value->u.raw, sizeof id);
        const struct api_lent *known = keep ? lent_find(texts, LENT_LABEL, id) : nullptr;
        out->u.term.kind = CN_RDF_BLANK;
        if (known == nullptr) {
            uint8_t text[21];
            uint32_t n = 0;
            for (uint64_t rest = id; n == 0 || rest != 0; rest /= 10)
                text[sizeof text - ++n] = (uint8_t)('0' + rest % 10);
            text[sizeof text - ++n] = 'b';
            void *label = nullptr;
            CN_TRY(api_texts_alloc(run, texts, n, &label));
            memcpy(label, text + sizeof text - n, n);
            CN_TRY(lent_keep(run, texts, keep, LENT_LABEL, id, label, n));
            out->u.term.lexical = label;
            out->u.term.lexical_len = n;
        } else {
            out->u.term.lexical = known->ptr;
            out->u.term.lexical_len = (uint32_t)known->len;
        }
        return CN_OK;
    }
    if (value->tag != FMT_TAG_RDF_LITERAL) return CN_OK;
    // The body: the lexical form and the language as string bodies around the datatype id, then the direction.
    base_cursor body = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
    uint64_t lexical_len = 0, lang_len = 0, datatype = 0;
    const uint8_t *lexical = nullptr, *lang = nullptr;
    uint8_t direction = 0;
    if (!base_rd_leb128(&body, &lexical_len) || !base_rd_bytes(&body, lexical_len, &lexical) ||
        !base_rd_u64le(&body, &datatype) || !base_rd_leb128(&body, &lang_len) ||
        !base_rd_bytes(&body, lang_len, &lang) || !base_rd_u8(&body, &direction) || lang_len > UINT16_MAX)
        return CN_ERR_CORRUPT_PAGE;
    out->u.term.kind = CN_RDF_LITERAL;
    out->u.term.lexical = lexical;
    out->u.term.lexical_len = (uint32_t)lexical_len;
    out->u.term.lang = lang_len == 0 ? nullptr : lang;
    out->u.term.lang_len = (uint16_t)lang_len;
    out->u.term.direction = direction;
    if (!keep) api_vc_lock(vc);
    cn_status status = datatype_iri(vc, datatype, &out->u.term.datatype, &out->u.term.datatype_len);
    if (!keep) api_vc_unlock(vc);
    return status;
}

static cn_status text_put(struct val_sink *sink, const uint8_t *bytes, uint64_t n)
{
    for (uint64_t at = 0; at < n;) {
        const uint32_t part = n - at < (1u << 30) ? (uint32_t)(n - at) : 1u << 30;
        CN_TRY(sink->write(sink, bytes + at, part));
        at += part;
    }
    return CN_OK;
}

static cn_status zeros_put(struct val_sink *sink, uint64_t n)
{
    uint8_t zeros[64];
    memset(zeros, '0', sizeof zeros);
    for (; n > sizeof zeros; n -= sizeof zeros) CN_TRY(sink->write(sink, zeros, sizeof zeros));
    return sink->write(sink, zeros, (uint32_t)n);
}

/* The to-scientific-string of val_text: plain when the exponent is at most 0 and the adjusted exponent at least -6.
 * Otherwise it is one digit, the others after a point, and E with the signed adjusted exponent. */
static cn_status decimal_text(const cn_value *value, struct val_sink *sink)
{
    const uint8_t *digits = (const uint8_t *)value->u.decimal.digits;
    const uint64_t len = value->u.decimal.digits_len;
    const int64_t scale = value->u.decimal.scale;
    if (digits == nullptr || len == 0 || value->u.decimal.negative > 1 || scale == INT64_MIN ||
        (digits[0] == '0' && (len > 1 || value->u.decimal.negative)))
        return CN_ERR_ARGUMENT;
    for (uint64_t i = 0; i < len; i++)
        if (digits[i] < '0' || digits[i] > '9') return CN_ERR_ARGUMENT;
    if (value->u.decimal.negative) CN_TRY(sink->write(sink, (const uint8_t *)"-", 1));
    const bool below = scale >= 0 && (uint64_t)scale > len - 1;
    uint64_t magnitude = below ? (uint64_t)scale - (len - 1) : len - 1 - (uint64_t)scale;
    if (scale >= 0 && (!below || magnitude <= 6)) {
        const uint64_t whole = (uint64_t)scale < len ? len - (uint64_t)scale : 0;
        if (whole == 0) {
            CN_TRY(sink->write(sink, (const uint8_t *)"0.", 2));
            CN_TRY(zeros_put(sink, (uint64_t)scale - len));
            return text_put(sink, digits, len);
        }
        CN_TRY(text_put(sink, digits, whole));
        if (whole == len) return CN_OK;
        CN_TRY(sink->write(sink, (const uint8_t *)".", 1));
        return text_put(sink, digits + whole, len - whole);
    }
    CN_TRY(sink->write(sink, digits, 1));
    if (len > 1) {
        CN_TRY(sink->write(sink, (const uint8_t *)".", 1));
        CN_TRY(text_put(sink, digits + 1, len - 1));
    }
    CN_TRY(sink->write(sink, (const uint8_t *)(below ? "E-" : "E+"), 2));
    uint8_t text[20];
    uint32_t n = 0;
    do text[sizeof text - ++n] = (uint8_t)('0' + magnitude % 10);
    while ((magnitude /= 10) != 0);
    return sink->write(sink, text + sizeof text - n, n);
}

/* The id of a blank node label the engine lends: b and the id in decimal, with no leading zero. */
static bool blank_id(const cn_value *value, uint64_t *id)
{
    const uint8_t *lexical = value->u.term.lexical;
    const uint64_t len = value->u.term.lexical_len;
    *id = 0;
    if (lexical == nullptr || len < 2 || len > 21 || lexical[0] != 'b' || (lexical[1] == '0' && len > 2)) return false;
    for (uint64_t i = 1; i < len; i++)
        if (lexical[i] < '0' || lexical[i] > '9' || ckd_mul(id, *id, 10) || ckd_add(id, *id, lexical[i] - '0'))
            return false;
    return true;
}

/* The text of a decimal for val_dec_parse: the sign, the digits, E and the negated scale, read as one source. */
struct decimal_src {
    const cn_value *value;
    uint8_t exponent[24];
    uint32_t exponent_len;
};

static cn_status decimal_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct decimal_src *text = src->ctx;
    const uint64_t sign = text->value->u.decimal.negative, digits = text->value->u.decimal.digits_len;
    *n = 0;
    while (*n < cap && off < src->len) {
        if (off < sign) {
            dst[(*n)++] = '-';
            off++;
        } else if (off < sign + digits) {
            const uint64_t at = off - sign, part = digits - at < cap - *n ? digits - at : cap - *n;
            memcpy(dst + *n, text->value->u.decimal.digits + at, part);
            *n += (uint32_t)part;
            off += part;
        } else {
            dst[(*n)++] = text->exponent[off - sign - digits];
            off++;
        }
    }
    return CN_OK;
}

/* The pad bytes of a decimal or an RDF term, which cn_batch_value leaves zero. */
static bool api_value_pads_zero(const cn_value *value)
{
    const uint8_t *pad = value->type == CN_TYPE_DECIMAL    ? value->u.decimal.pad
                         : value->type == CN_TYPE_RDF_TERM ? value->u.term.pad
                                                           : nullptr;
    const uint32_t n = value->type == CN_TYPE_DECIMAL ? sizeof value->u.decimal.pad : sizeof value->u.term.pad;
    for (uint32_t i = 0; pad != nullptr && i < n; i++)
        if (pad[i] != 0) return false;
    return true;
}

#define LITERAL_LANG_STRING "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString"
#define LITERAL_XSD_STRING  "http://www.w3.org/2001/XMLSchema#string"

cn_status api_literal_check(const cn_value *value, uint64_t *id_at, cn_slice *datatype)
{
    const struct cn_value *v = value;
    if (v->flags != 0 || (v->u.term.lexical == nullptr && v->u.term.lexical_len != 0) ||
        (v->u.term.datatype == nullptr && v->u.term.datatype_len != 0) ||
        (v->u.term.lang == nullptr && v->u.term.lang_len != 0) ||
        (v->u.term.datatype_len != 0 && v->u.term.lang_len != 0) || !api_value_pads_zero(v))
        return CN_ERR_ARGUMENT;
    *datatype = (cn_slice){v->u.term.datatype, v->u.term.datatype_len};
    if (datatype->len == 0) {
        const char *iri = v->u.term.lang_len != 0 ? LITERAL_LANG_STRING : LITERAL_XSD_STRING;
        *datatype = (cn_slice){(const uint8_t *)iri, strlen(iri)};
    }
    *id_at = 1 + base_leb128_size(v->u.term.lexical_len) + v->u.term.lexical_len;
    return CN_OK;
}

cn_status api_literal_encode(const cn_value *value, struct val_sink *sink)
{
    const struct cn_value *v = value;
    const uint8_t zero[8] = {0};
    uint8_t head[11] = {FMT_TAG_RDF_LITERAL};
    base_wcursor cur = {head + 1, head + sizeof head};
    if (!base_wr_leb128(&cur, v->u.term.lexical_len)) return CN_ERR_INTERNAL;
    CN_TRY(sink->write(sink, head, (uint32_t)(cur.p - head)));
    for (uint64_t off = 0; off < v->u.term.lexical_len;) {
        const uint64_t left = v->u.term.lexical_len - off;
        const uint32_t part = left < UINT32_MAX ? (uint32_t)left : UINT32_MAX;
        CN_TRY(sink->write(sink, v->u.term.lexical + off, part));
        off += part;
    }
    cur = (base_wcursor){head, head + sizeof head};
    if (!base_wr_bytes(&cur, zero, sizeof zero) || !base_wr_leb128(&cur, v->u.term.lang_len)) return CN_ERR_INTERNAL;
    CN_TRY(sink->write(sink, head, (uint32_t)(cur.p - head)));
    if (v->u.term.lang_len != 0) CN_TRY(sink->write(sink, v->u.term.lang, v->u.term.lang_len));
    return sink->write(sink, &v->u.term.direction, 1);
}

cn_status api_value_encode(const cn_value *value, struct val_sink *sink)
{
    val_ref scalar = {.tag = FMT_TAG_NULL};
    if (value->flags != 0 || !api_value_pads_zero(value)) return CN_ERR_ARGUMENT;
    if (value->type == CN_TYPE_DECIMAL) {
        const char *digits = value->u.decimal.digits;
        const uint64_t len = value->u.decimal.digits_len;
        if (digits == nullptr || len == 0 || value->u.decimal.negative > 1 || value->u.decimal.scale == INT64_MIN ||
            (digits[0] == '0' && (len > 1 || value->u.decimal.negative)))
            return CN_ERR_ARGUMENT;
        for (uint64_t i = 0; i < len; i++)
            if (digits[i] < '0' || digits[i] > '9') return CN_ERR_ARGUMENT;
        struct decimal_src text = {.value = value};
        // E, then the negated scale: the value is digits x 10^-scale.
        const int64_t exponent = -value->u.decimal.scale;
        uint64_t magnitude = exponent < 0 ? 0 - (uint64_t)exponent : (uint64_t)exponent;
        uint8_t back[20];
        uint32_t n = 0;
        do back[n++] = (uint8_t)('0' + magnitude % 10);
        while ((magnitude /= 10) != 0);
        text.exponent[text.exponent_len++] = 'E';
        if (exponent < 0) text.exponent[text.exponent_len++] = '-';
        while (n > 0) text.exponent[text.exponent_len++] = back[--n];
        const struct base_src src = {value->u.decimal.negative + len + text.exponent_len, decimal_read, &text};
        return val_dec_parse(&src, sink);
    }
    if (value->type == CN_TYPE_VECTOR) {
        // The body is the element kind, the dimension and the elements. One larger than an inline value is written as
        // it is, for a builder that checks it whole.
        const uint32_t size = value->u.vector.element == CN_VEC_F16   ? 2
                              : value->u.vector.element == CN_VEC_F32 ? 4
                              : value->u.vector.element == CN_VEC_F64 ? 8
                              : value->u.vector.element == CN_VEC_I8  ? 1
                                                                      : 0;
        uint8_t body[FMT_INLINE_VALUE_MAX];
        if (size == 0 || (value->u.vector.data == nullptr && value->u.vector.dim != 0)) return CN_ERR_ARGUMENT;
        if ((uint64_t)value->u.vector.dim * size > sizeof body - 5) {
            const uint8_t head[2] = {FMT_TAG_VECTOR, (uint8_t)value->u.vector.element};
            CN_TRY(sink->write(sink, head, 2));
            CN_TRY(sink->write(sink, (const uint8_t *)&value->u.vector.dim, 4));
            const uint8_t *data = value->u.vector.data;
            for (uint64_t left = (uint64_t)value->u.vector.dim * size; left > 0;) {
                const uint32_t part = left < (1u << 30) ? (uint32_t)left : 1u << 30;
                CN_TRY(sink->write(sink, data, part));
                data += part;
                left -= part;
            }
            return CN_OK;
        }
        body[0] = (uint8_t)value->u.vector.element;
        memcpy(body + 1, &value->u.vector.dim, 4);
        if (value->u.vector.dim != 0) memcpy(body + 5, value->u.vector.data, (size_t)value->u.vector.dim * size);
        scalar = (val_ref){.tag = FMT_TAG_VECTOR, .u.s = {body, 5 + (uint64_t)value->u.vector.dim * size}};
        return val_encode(&scalar, sink);
    }
    if (value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_BLANK) {
        uint64_t id = 0;
        if (!blank_id(value, &id)) return CN_ERR_ARGUMENT;
        scalar.tag = FMT_TAG_BLANK_NODE;
        memcpy(scalar.u.raw, &id, sizeof id);
        return val_encode(&scalar, sink);
    }
    CN_TRY(api_value_to_val(value, &scalar));
    return val_encode(&scalar, sink);
}

cn_status api_term_text(const cn_value *value, bool json, struct val_sink *sink)
{
    const uint8_t style = json ? VAL_TEXT_JSON : VAL_TEXT_PLAIN;
    if (value->type == CN_TYPE_DECIMAL) return decimal_text(value, sink);
    const uint8_t *lexical = value->u.term.lexical;
    const uint64_t len = value->u.term.lexical_len;
    if (lexical == nullptr && len != 0) return CN_ERR_ARGUMENT;
    if (value->u.term.kind == CN_RDF_LITERAL) {
        // An RDF literal is its lexical form.
        const val_ref text = {.tag = FMT_TAG_STRING, .u.s = {lexical, len}};
        return val_text(&text, style, sink);
    }
    // A blank node: the label the engine lends, b and the id.
    uint64_t id = 0;
    if (value->u.term.kind != CN_RDF_BLANK || !blank_id(value, &id)) return CN_ERR_ARGUMENT;
    val_ref blank = {.tag = FMT_TAG_BLANK_NODE};
    memcpy(blank.u.raw, &id, sizeof id);
    return val_text(&blank, style, sink);
}
