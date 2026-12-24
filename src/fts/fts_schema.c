/* CREATE FULLTEXT INDEX and CREATE VECTOR INDEX: their OPTIONS map, {indexConfig: {name: value, ...}}, and the part of
 * exec_schema.c that belongs to the full-text index. */
#include <string.h>

#include "exec.h"
#include "fts.h"
#include "mem.h"

struct options_work {
    struct val_items outer, config;
};
static_assert(sizeof(struct options_work) <= MEM_SLAB_BYTES);

cn_status fts_option_error(struct exec_ctx *ctx, cn_slice name, const char *message)
{
    base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, message);
    if (name.len != 0) base_error_set_diag(ctx->run.error, CN_DIAG_OTHER, name);
    return CN_ERR_ARGUMENT;
}

static bool key_is(const val_ref *key, const char *word)
{
    return key->u.s.ptr != nullptr && key->u.s.len == strlen(word) && memcmp(key->u.s.ptr, word, key->u.s.len) == 0;
}

static cn_slice key_name(const val_ref *key)
{
    return key->u.s.ptr != nullptr ? (cn_slice){key->u.s.ptr, key->u.s.len} : (cn_slice){0};
}

static cn_status config_read(struct exec_ctx *ctx, struct options_work *work, fts_option_fn *fn, void *arg)
{
    for (;;) {
        val_ref key, value;
        cn_status status = val_items_next(&work->outer, &key, &value);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (!key_is(&key, "indexConfig")) return fts_option_error(ctx, key_name(&key), "unknown index option");
        if (value.tag != FMT_TAG_MAP && value.tag != FMT_TAG_LOB_REF)
            return fts_option_error(ctx, key_name(&key), "indexConfig must be a map");
        status = val_items_open_item(&work->config, &work->outer);
        if (status == CN_ERR_TYPE) return fts_option_error(ctx, key_name(&key), "indexConfig must be a map");
        CN_TRY(status);
        for (;;) {
            status = val_items_next(&work->config, &key, &value);
            if (status == CN_EOF) break;
            CN_TRY(status);
            // A name or value too long to be inline is longer than any option accepts.
            if (key.u.s.ptr == nullptr) return fts_option_error(ctx, (cn_slice){0}, "unknown index option");
            CN_TRY(fn(arg, key_name(&key), &value));
        }
    }
}

cn_status fts_options_read(struct exec_ctx *ctx, const val_ref *options, fts_option_fn *fn, void *arg)
{
    if (options->tag == FMT_TAG_NULL) return CN_OK;
    if (options->tag != FMT_TAG_MAP && options->tag != FMT_TAG_LOB_REF)
        return fts_option_error(ctx, (cn_slice){0}, "OPTIONS must be a map");
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
    struct options_work *work = slab.ptr;
    cn_status status = val_items_open(&work->outer, options, ctx->run.pool);
    if (status == CN_ERR_TYPE) status = fts_option_error(ctx, (cn_slice){0}, "OPTIONS must be a map");
    if (status == CN_OK) status = config_read(ctx, work, fn, arg);
    mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
    return status;
}

bool fts_option_is(cn_slice name, const char *word)
{
    const size_t n = strlen(word);
    if (name.len != n) return false;
    for (size_t i = 0; i < n; i++) {
        const uint8_t c = name.ptr[i];
        if ((c >= 'A' && c <= 'Z' ? c + 32 : c) != (uint8_t)word[i]) return false;
    }
    return true;
}

struct fts_options {
    struct exec_ctx *ctx;
    struct fts_tok_spec spec;
    bool diacritics_set;
};

static cn_status string_option(struct fts_options *opts, cn_slice name, const val_ref *value, cn_slice *out)
{
    if (value->tag != FMT_TAG_STRING) return fts_option_error(opts->ctx, name, "index option must be a string");
    if (value->u.s.ptr == nullptr) return fts_option_error(opts->ctx, name, "index option too long");
    *out = (cn_slice){value->u.s.ptr, value->u.s.len};
    return CN_OK;
}

static cn_status fts_option(void *arg, cn_slice name, const val_ref *value)
{
    struct fts_options *opts = arg;
    cn_slice text = {0};
    if (fts_option_is(name, "fulltext.analyzer")) {
        CN_TRY(string_option(opts, name, value, &text));
        opts->spec.kind = fts_option_is(text, "unicode61") ? FTS_TOK_UNICODE61
                          : fts_option_is(text, "porter")  ? FTS_TOK_PORTER
                          : fts_option_is(text, "trigram") ? FTS_TOK_TRIGRAM
                                                           : 0;
        return opts->spec.kind != 0 ? CN_OK : fts_option_error(opts->ctx, text, "unknown full-text analyzer");
    }
    if (fts_option_is(name, "fulltext.remove_diacritics")) {
        if (value->tag != FMT_TAG_INTEGER || value->u.i < 0 || value->u.i > 2)
            return fts_option_error(opts->ctx, name, "remove_diacritics must be 0, 1 or 2");
        opts->spec.remove_diacritics = (uint8_t)value->u.i;
        opts->diacritics_set = true;
        return CN_OK;
    }
    if (fts_option_is(name, "fulltext.case_sensitive")) {
        if (value->tag != FMT_TAG_TRUE && value->tag != FMT_TAG_FALSE)
            return fts_option_error(opts->ctx, name, "case_sensitive must be a boolean");
        opts->spec.case_sensitive = value->tag == FMT_TAG_TRUE;
        return CN_OK;
    }
    if (fts_option_is(name, "fulltext.tokenchars")) return string_option(opts, name, value, &opts->spec.tokenchars);
    if (fts_option_is(name, "fulltext.separators")) return string_option(opts, name, value, &opts->spec.separators);
    return fts_option_error(opts->ctx, name, "unknown index option");
}

static cn_status fts_kind_spec(struct exec_ctx *ctx, const val_ref *options, uint8_t *out, uint32_t cap, uint32_t *len)
{
    struct fts_options opts = {.ctx = ctx, .spec = {.kind = FTS_TOK_UNICODE61}};
    CN_TRY(fts_options_read(ctx, options, fts_option, &opts));
    // This is SQLite's default for the word tokenizers; trigram has no such option.
    if (!opts.diacritics_set && opts.spec.kind != FTS_TOK_TRIGRAM) opts.spec.remove_diacritics = 1;
    const struct fts_tok_spec *spec = &opts.spec;
    const uint64_t need = 5 + base_leb128_size(spec->tokenchars.len) + spec->tokenchars.len +
                          base_leb128_size(spec->separators.len) + spec->separators.len;
    if (need > cap) return fts_option_error(ctx, (cn_slice){0}, "tokenchars and separators do not fit the index entry");
    // need bounds the size of the encoding, so the cap bytes of out can hold it.
    const cn_status status = fts_spec_encode(spec, out, len);
    if (status == CN_ERR_ARGUMENT) return fts_option_error(ctx, (cn_slice){0}, "invalid full-text analyzer options");
    return status;
}

static cn_status fts_kind_open(void *build, struct exec_ctx *ctx, const struct cat_index *index)
{
    return fts_build_open(build, ctx, index);
}

static cn_status fts_kind_step(void *build, struct sch_wait_desc *wait, bool *done)
{
    return fts_build_step(build, wait, done);
}

static void fts_kind_close(void *build)
{
    fts_build_close(build);
}

static_assert(sizeof(struct fts_build) <= EXEC_INDEX_BUILD_BYTES);
const struct exec_index_kind fts_index_kind = {fts_kind_spec, fts_kind_open, fts_kind_step, fts_kind_close};
