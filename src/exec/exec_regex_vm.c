#include "exec_regex.h"

#include <string.h>

enum : uint32_t { CANCEL_STEPS = 4096, RX_WINDOW = 252 };

static cn_status tick(struct exec_regex *rx)
{
    if (++rx->steps % CANCEL_STEPS == 0 && rx->ctx->run.cancel != nullptr && atomic_load(rx->ctx->run.cancel) != 0)
        return CN_ERR_CANCELLED;
    return CN_OK;
}

void rx_mem_open(struct rx_mem *mem, struct run_ctx *run)
{
    *mem = (struct rx_mem){.run = run};
    if (mem_slab_get(run->runtime, run->account, &mem->slab) != CN_OK) mem->slab.ptr = nullptr;
}

static void rx_mem_close(struct rx_mem *mem)
{
    if (mem->slab.ptr != nullptr) mem_slab_put(mem->run->runtime, mem->run->account, mem->slab);
    *mem = (struct rx_mem){0};
}

void rx_vec_open(struct rx_vec *vec, struct rx_mem *mem, uint32_t elem, uint64_t want)
{
    *vec = (struct rx_vec){.mem = mem, .elem = elem};
    if (mem->slab.ptr == nullptr || want == 0) return;
    uint64_t room = (MEM_SLAB_BYTES - mem->used) / elem;
    vec->cap = want < room ? want : room;
    if (vec->cap == 0) return;
    vec->ptr = (uint8_t *)mem->slab.ptr + mem->used;
    uint64_t bytes = vec->cap * elem;
    memset(vec->ptr, 0, bytes);
    mem->used += (uint32_t)((bytes + 7) & ~(uint64_t)7);
}

void rx_vec_close(struct rx_vec *vec)
{
    if (vec->paged) pc_array_close(&vec->arr);
    vec->paged = false;
    vec->ptr = nullptr;
    vec->cap = 0;
}

cn_status rx_vec_get(struct rx_vec *vec, uint64_t idx, void *dst)
{
    if (vec->paged) return pc_array_get(&vec->arr, idx, dst);
    if (idx < vec->cap)
        memcpy(dst, vec->ptr + idx * vec->elem, vec->elem);
    else
        memset(dst, 0, vec->elem);
    return CN_OK;
}

cn_status rx_vec_set(struct rx_vec *vec, uint64_t idx, const void *src)
{
    if (!vec->paged && idx < vec->cap) {
        memcpy(vec->ptr + idx * vec->elem, src, vec->elem);
        return CN_OK;
    }
    if (!vec->paged) {
        CN_TRY(pc_array_open(&vec->arr, vec->mem->run, vec->elem, 0));
        vec->paged = true;
        if (vec->cap > 0) CN_TRY(pc_array_write_run(&vec->arr, 0, vec->cap, vec->ptr));
        vec->cap = 0;
    }
    return pc_array_set(&vec->arr, idx, src);
}

struct rx_in {
    const struct fn_text *text;
    uint64_t at;
    uint32_t n;
    uint8_t buf[RX_WINDOW];
};

struct rx_run {
    struct exec_regex *rx;
    uint64_t len;
    uint8_t mode;
    struct rx_in in;
    struct rx_vec cls_stack;
    uint32_t word_mask;
    uint32_t word_mask_u;

    bool word_negated;
};

static cn_status in_bytes(struct rx_run *run, uint64_t pos, uint32_t want, const uint8_t **out)
{
    struct rx_in *in = &run->in;
    const struct fn_text *text = in->text;
    if (!text->large) {
        *out = text->bytes + pos;
        return CN_OK;
    }
    uint64_t left = text->len - pos;
    uint32_t need = left < want ? (uint32_t)left : want;
    if (pos < in->at || pos + need > in->at + in->n) {
        uint32_t n = left < sizeof in->buf ? (uint32_t)left : (uint32_t)sizeof in->buf;
        CN_TRY(fn_text_at(text, pos, in->buf, n));
        in->at = pos;
        in->n = n;
    }
    *out = in->buf + (pos - in->at);
    return CN_OK;
}

static cn_status in_cp(struct rx_run *run, uint64_t pos, uint32_t *cp, uint32_t *n)
{
    *cp = 0;
    *n = 0;
    if (pos >= run->len) return CN_OK;
    const uint8_t *bytes = nullptr;
    CN_TRY(in_bytes(run, pos, 4, &bytes));
    size_t got = base_utf8_next(bytes, run->len - pos < 4 ? (size_t)(run->len - pos) : 4, cp);
    if (got == 0) {
        *cp = 0xFFFD;
        got = 1;
    }
    *n = (uint32_t)got;
    return CN_OK;
}

static cn_status in_cp_before(struct rx_run *run, uint64_t pos, uint32_t *cp, uint32_t *n)
{
    *cp = 0;
    *n = 0;
    if (pos == 0) return CN_OK;
    uint64_t low = pos < 4 ? 0 : pos - 4;
    const uint8_t *bytes = nullptr;
    CN_TRY(in_bytes(run, low, (uint32_t)(pos - low), &bytes));
    uint64_t start = pos - 1;
    while (start > low && (bytes[start - low] & 0xC0) == 0x80) start--;
    size_t got = base_utf8_next(bytes + (start - low), (size_t)(pos - start), cp);
    if (got != pos - start) {
        *cp = 0xFFFD;
        start = pos - 1;
    }
    *n = (uint32_t)(pos - start);
    return CN_OK;
}

static uint32_t fold_key(uint32_t cp, uint8_t flags)
{
    if (flags & RXF_CI_UNICODE) return base_ucd_fold(cp);
    if (flags & RXF_CI) return cp >= 'A' && cp <= 'Z' ? cp + 32 : cp;
    return cp;
}

static uint32_t case_variants(uint32_t cp, uint8_t flags, uint32_t *out)
{
    uint32_t n = 0;
    out[n++] = cp;
    if (!(flags & RXF_CI)) return n;
    if (!(flags & RXF_CI_UNICODE)) {
        if (cp >= 'A' && cp <= 'Z') out[n++] = cp + 32;
        if (cp >= 'a' && cp <= 'z') out[n++] = cp - 32;
        return n;
    }
    uint32_t folded = base_ucd_fold(cp);
    out[n++] = folded;
    uint32_t mapped[3];
    if (base_ucd_upper(cp, mapped) == 1) out[n++] = mapped[0];
    if (base_ucd_lower(cp, mapped) == 1) out[n++] = mapped[0];
    if (base_ucd_upper(folded, mapped) == 1) out[n++] = mapped[0];
    if (base_ucd_lower(folded, mapped) == 1) out[n++] = mapped[0];
    return n;
}

static cn_status ranges_has(struct rx_run *run, uint32_t first, uint32_t count, uint32_t cp, bool *has)
{
    uint64_t low = first, high = (uint64_t)first + count;
    *has = false;
    while (low < high) {
        uint64_t mid = low + (high - low) / 2;
        struct rx_range r;
        CN_TRY(rx_vec_get(&run->rx->ranges, mid, &r));
        if (cp < r.lo) {
            high = mid;
        } else if (cp > r.hi) {
            low = mid + 1;
        } else {
            *has = true;
            return CN_OK;
        }
    }
    return CN_OK;
}

static cn_status stack_put(struct rx_run *run, uint64_t idx, bool value)
{
    uint8_t v = value ? 1 : 0;
    return rx_vec_set(&run->cls_stack, idx, &v);
}

static cn_status stack_get(struct rx_run *run, uint64_t idx, bool *value)
{
    uint8_t v = 0;
    CN_TRY(rx_vec_get(&run->cls_stack, idx, &v));
    *value = v != 0;
    return CN_OK;
}

static cn_status cls_eval(struct rx_run *run, uint64_t first, uint64_t count, uint32_t cp, bool *out)
{
    uint64_t sp = 0;
    for (uint64_t i = 0; i < count; i++) {
        struct rx_cls_op op;
        CN_TRY(rx_vec_get(&run->rx->cls, first + i, &op));
        CN_TRY(tick(run->rx));
        switch (op.kind) {
        case RXC_RANGES: {
            bool has = false;
            CN_TRY(ranges_has(run, op.a, op.b, cp, &has));
            CN_TRY(stack_put(run, sp++, has));
            break;
        }
        case RXC_CAT: {
            uint8_t cat = base_ucd_category(cp);
            bool has = cat < 32 && ((op.a >> cat) & 1u) != 0;
            CN_TRY(stack_put(run, sp++, has));
            break;
        }
        case RXC_SCRIPT: CN_TRY(stack_put(run, sp++, base_ucd_script(cp) == op.a)); break;
        case RXC_BLOCK: CN_TRY(stack_put(run, sp++, base_ucd_block(cp) == op.a)); break;
        case RXC_SPACE: CN_TRY(stack_put(run, sp++, base_ucd_is_space(cp))); break;
        case RXC_ALPHABETIC: CN_TRY(stack_put(run, sp++, base_ucd_is_alphabetic(cp))); break;
        case RXC_LOWERCASE: CN_TRY(stack_put(run, sp++, base_ucd_is_lowercase(cp))); break;
        case RXC_UPPERCASE: CN_TRY(stack_put(run, sp++, base_ucd_is_uppercase(cp))); break;
        case RXC_AND:
        case RXC_OR: {
            bool x = false, y = false;
            CN_TRY(stack_get(run, sp - 2, &x));
            CN_TRY(stack_get(run, sp - 1, &y));
            sp--;
            CN_TRY(stack_put(run, sp - 1, op.kind == RXC_AND ? (x && y) : (x || y)));
            break;
        }
        case RXC_NOT: {
            bool x = false;
            CN_TRY(stack_get(run, sp - 1, &x));
            CN_TRY(stack_put(run, sp - 1, !x));
            break;
        }
        default: return CN_ERR_INTERNAL;
        }
    }
    if (sp != 1) return CN_ERR_INTERNAL;
    return stack_get(run, 0, out);
}

static cn_status class_holds(struct rx_run *run, const struct rx_insn *in, uint32_t cp, bool *ok)
{
    uint32_t variants[6];
    uint32_t n = case_variants(cp, in->flags, variants);
    *ok = false;
    for (uint32_t v = 0; v < n && !*ok; v++) CN_TRY(cls_eval(run, in->z, in->a, variants[v], ok));
    if (in->flags & RXF_NEGATE) *ok = !*ok;
    return CN_OK;
}

static cn_status consumes(struct rx_run *run, const struct rx_insn *in, uint32_t cp, bool *ok)
{
    if (in->op == RX_CHAR) {
        *ok = fold_key(cp, in->flags) == fold_key(in->a, in->flags);
        return CN_OK;
    }
    return class_holds(run, in, cp, ok);
}

static bool is_term(uint32_t cp, bool unix_lines)
{
    if (unix_lines) return cp == '\n';
    return cp == '\n' || cp == '\r' || cp == 0x85 || cp == 0x2028 || cp == 0x2029;
}

static cn_status is_word(struct rx_run *run, uint32_t cp, uint32_t n, bool unicode, bool *word)
{
    if (n == 0) {
        *word = false;
        return CN_OK;
    }
    uint8_t cat = base_ucd_category(cp);
    uint32_t mask = unicode ? run->word_mask_u : run->word_mask;
    bool in_mask = cat < 32 && ((mask >> cat) & 1u) != 0;
    if (unicode)
        *word = base_ucd_is_alphabetic(cp) || in_mask || cp == 0x200c || cp == 0x200d;
    else
        *word = run->word_negated ? !in_mask : (in_mask || cp == '_');
    return CN_OK;
}

static cn_status assert_holds(struct rx_run *run, uint64_t pos, uint32_t kind, bool *ok)
{
    bool unix_lines = (kind & RXA_UNIX) != 0;
    bool unicode_word = (kind & RXA_UNICODE) != 0;
    kind &= ~(uint32_t)(RXA_UNIX | RXA_UNICODE);
    uint32_t prev = 0, prev_n = 0, cur = 0, cur_n = 0;
    CN_TRY(in_cp_before(run, pos, &prev, &prev_n));
    CN_TRY(in_cp(run, pos, &cur, &cur_n));
    uint64_t len = run->len;
    switch (kind) {
    case RXA_BEGIN: *ok = pos == 0; break;
    case RXA_END: *ok = pos == len; break;
    case RXA_FROM: *ok = pos == run->rx->from; break;
    case RXA_END_FINAL: {
        if (pos == len) {
            *ok = true;
        } else if (unix_lines) {
            *ok = pos + 1 == len && cur == '\n';
        } else if (pos + 1 == len) {
            *ok = is_term(cur, false) && !(cur == '\n' && prev == '\r' && prev_n > 0);
        } else if (pos + 2 == len) {
            uint32_t next = 0, next_n = 0;
            CN_TRY(in_cp(run, pos + cur_n, &next, &next_n));
            *ok = cur == '\r' && next == '\n';
        } else {
            *ok = false;
        }
        break;
    }
    case RXA_LINE_BEGIN:
        *ok = pos != len && (pos == 0 || (is_term(prev, unix_lines) && !(prev == '\r' && cur == '\n' && !unix_lines)));
        break;
    case RXA_LINE_END:
        *ok = pos == len || (is_term(cur, unix_lines) && !(cur == '\n' && prev == '\r' && !unix_lines));
        break;
    case RXA_WORD:
    case RXA_NOT_WORD: {
        bool before = false, after = false;
        CN_TRY(is_word(run, prev, prev_n, unicode_word, &before));
        CN_TRY(is_word(run, cur, cur_n, unicode_word, &after));
        *ok = (before != after) == (kind == RXA_WORD);
        break;
    }
    case RXA_XPATH_LINE_BEGIN: *ok = pos == 0 || (prev_n > 0 && prev == '\n'); break;
    case RXA_XPATH_LINE_END: *ok = pos == len || cur == '\n'; break;
    default: return CN_ERR_INTERNAL;
    }
    return CN_OK;
}

struct pike {
    struct rx_run *run;
    uint64_t n_caps, n_slots, top, n[2], stamp[2], next_stamp;
    struct rx_vec dense[2], slots[2], seen, cur, stack;
};

struct pike_frame {
    uint64_t slot;
    uint64_t val;
};
static_assert(sizeof(struct pike_frame) == 16);

static cn_status pike_push(struct pike *vm, uint64_t slot, uint64_t val)
{
    const struct pike_frame frame = {slot, val};
    CN_TRY(rx_vec_set(&vm->stack, vm->top, &frame));
    vm->top++;
    return CN_OK;
}

static cn_status pike_add(struct pike *vm, uint32_t list, uint64_t pc, uint64_t pos)
{
    struct exec_regex *rx = vm->run->rx;
    CN_TRY(pike_push(vm, UINT64_MAX, pc));
    while (vm->top > 0) {
        struct pike_frame frame;
        CN_TRY(rx_vec_get(&vm->stack, --vm->top, &frame));
        if (frame.slot != UINT64_MAX) {
            CN_TRY(rx_vec_set(&vm->cur, frame.slot, &frame.val));
            continue;
        }
        uint64_t seen = 0;
        CN_TRY(rx_vec_get(&vm->seen, frame.val, &seen));
        if (seen == vm->stamp[list]) continue;
        CN_TRY(rx_vec_set(&vm->seen, frame.val, &vm->stamp[list]));
        CN_TRY(tick(rx));
        struct rx_insn insn;
        CN_TRY(rx_vec_get(&rx->code, frame.val, &insn));
        switch (insn.op) {
        case RX_SPLIT:
            CN_TRY(pike_push(vm, UINT64_MAX, insn.y));
            CN_TRY(pike_push(vm, UINT64_MAX, insn.x));
            break;
        case RX_JMP: CN_TRY(pike_push(vm, UINT64_MAX, insn.x)); break;
        case RX_SAVE:
        case RX_MARK: {
            uint64_t slot = insn.op == RX_SAVE ? insn.a : 2 * (uint64_t)rx->n_groups + insn.a;
            if (insn.op == RX_MARK || insn.a < vm->n_caps) {
                uint64_t old = 0, now = pos + 1;
                CN_TRY(rx_vec_get(&vm->cur, slot, &old));
                CN_TRY(pike_push(vm, slot, old));
                CN_TRY(rx_vec_set(&vm->cur, slot, &now));
            }
            CN_TRY(pike_push(vm, UINT64_MAX, insn.x));
            break;
        }
        case RX_CHECK: {
            uint64_t mark = 0;
            CN_TRY(rx_vec_get(&vm->cur, 2 * (uint64_t)rx->n_groups + insn.a, &mark));
            CN_TRY(pike_push(vm, UINT64_MAX, mark == pos + 1 ? insn.y : insn.x));
            break;
        }
        case RX_ASSERT: {
            bool ok = false;
            CN_TRY(assert_holds(vm->run, pos, insn.a, &ok));
            if (ok) CN_TRY(pike_push(vm, UINT64_MAX, insn.x));
            break;
        }
        default: {
            uint64_t t = vm->n[list]++;
            CN_TRY(rx_vec_set(&vm->dense[list], t, &frame.val));
            for (uint64_t j = 0; j < vm->n_slots; j++) {
                uint64_t value = 0;
                CN_TRY(rx_vec_get(&vm->cur, j, &value));
                CN_TRY(rx_vec_set(&vm->slots[list], t * vm->n_slots + j, &value));
            }
            break;
        }
        }
    }
    return CN_OK;
}

static cn_status pike_load(struct pike *vm, uint32_t list, uint64_t t, struct rx_vec *dest)
{
    for (uint64_t j = 0; j < vm->n_slots; j++) {
        uint64_t value = 0;
        CN_TRY(rx_vec_get(&vm->slots[list], t * vm->n_slots + j, &value));
        CN_TRY(rx_vec_set(dest, j, &value));
    }
    return CN_OK;
}

static cn_status pike_run(struct pike *vm, uint64_t from, bool *found)
{
    struct exec_regex *rx = vm->run->rx;
    uint32_t cl = 0;
    uint64_t pos = from;
    vm->stamp[cl] = ++vm->next_stamp;
    for (;;) {
        if (!*found && (vm->run->mode == EXEC_REGEX_SEARCH || pos == from)) {
            const uint64_t zero = 0;
            for (uint64_t j = 0; j < vm->n_slots; j++) CN_TRY(rx_vec_set(&vm->cur, j, &zero));
            CN_TRY(pike_add(vm, cl, 0, pos));
        }
        if (vm->n[cl] == 0 && (*found || vm->run->mode == EXEC_REGEX_FULL || pos == vm->run->len)) return CN_OK;
        uint32_t cp = 0, step = 0, nl = 1 - cl;
        CN_TRY(in_cp(vm->run, pos, &cp, &step));
        vm->n[nl] = 0;
        vm->stamp[nl] = ++vm->next_stamp;
        for (uint64_t t = 0; t < vm->n[cl]; t++) {
            uint64_t pc = 0;
            struct rx_insn insn;
            CN_TRY(rx_vec_get(&vm->dense[cl], t, &pc));
            CN_TRY(rx_vec_get(&rx->code, pc, &insn));
            if (insn.op == RX_MATCH) {
                if (vm->run->mode == EXEC_REGEX_FULL && pos != vm->run->len) continue;
                *found = true;
                if (vm->n_slots > 0) CN_TRY(pike_load(vm, cl, t, &rx->caps));
                break;
            }
            if (step == 0) continue;
            bool ok = false;
            CN_TRY(consumes(vm->run, &insn, cp, &ok));
            if (!ok) continue;
            CN_TRY(pike_load(vm, cl, t, &vm->cur));
            CN_TRY(pike_add(vm, nl, insn.x, pos + step));
        }
        if (step == 0) return CN_OK;
        pos += step;
        cl = nl;
    }
}

static cn_status pike_find(struct rx_run *run, uint64_t from, bool groups, bool *found)
{
    struct exec_regex *rx = run->rx;
    struct pike vm;
    memset(&vm, 0, sizeof vm);
    vm.run = run;
    vm.n_caps = groups ? 2 * (uint64_t)rx->n_groups : 0;
    vm.n_slots = 2 * (uint64_t)rx->n_groups + rx->n_regs;
    for (uint32_t l = 0; l < 2; l++) {
        rx_vec_open(&vm.dense[l], &rx->mem, sizeof(uint64_t), rx->n_code);
        rx_vec_open(&vm.slots[l], &rx->mem, sizeof(uint64_t), vm.n_slots * rx->n_code);
    }
    rx_vec_open(&vm.seen, &rx->mem, sizeof(uint64_t), rx->n_code);
    rx_vec_open(&vm.cur, &rx->mem, sizeof(uint64_t), vm.n_slots);
    rx_vec_open(&vm.stack, &rx->mem, sizeof(struct pike_frame), 2 * rx->n_code + 2 * vm.n_slots);
    cn_status status = pike_run(&vm, from, found);
    for (uint32_t l = 0; l < 2; l++) {
        rx_vec_close(&vm.dense[l]);
        rx_vec_close(&vm.slots[l]);
    }
    rx_vec_close(&vm.seen);
    rx_vec_close(&vm.cur);
    rx_vec_close(&vm.stack);
    return status;
}

enum : uint8_t { F_ALT = 1, F_RESTORE, F_BARRIER };

struct bt_frame {
    uint8_t kind;
    uint8_t pad[7];
    uint64_t pc, pos, val, aux, prev;
};
static_assert(sizeof(struct bt_frame) == 48);

struct bt {
    struct rx_run *run;
    struct rx_vec stack, memo;
    uint64_t top;
    uint64_t barrier;
};

static cn_status bt_get(struct bt *b, uint64_t idx, struct bt_frame *f)
{
    return rx_vec_get(&b->stack, idx, f);
}

static cn_status bt_push(struct bt *b, const struct bt_frame *f)
{
    CN_TRY(rx_vec_set(&b->stack, b->top, f));
    b->top++;
    return CN_OK;
}

static cn_status caps_get(struct bt *b, uint64_t slot, uint64_t *value)
{
    return rx_vec_get(&b->run->rx->caps, slot, value);
}

static cn_status slot_set(struct bt *b, uint64_t slot, uint64_t value)
{
    struct bt_frame restore = {.kind = F_RESTORE, .pos = slot};
    CN_TRY(caps_get(b, slot, &restore.val));
    CN_TRY(bt_push(b, &restore));
    return rx_vec_set(&b->run->rx->caps, slot, &value);
}

static cn_status memo_visit(struct bt *b, uint64_t row, uint64_t pos, bool *visited)
{
    uint64_t bit = row * (b->run->len + 1) + pos, word = 0;
    CN_TRY(rx_vec_get(&b->memo, bit / 64, &word));
    *visited = ((word >> (bit % 64)) & 1u) != 0;
    if (*visited) return CN_OK;
    word |= 1ull << (bit % 64);
    return rx_vec_set(&b->memo, bit / 64, &word);
}

static cn_status bt_cut(struct bt *b, uint64_t idx)
{
    uint64_t keep = idx;
    for (uint64_t i = idx + 1; i < b->top; i++) {
        struct bt_frame f;
        CN_TRY(bt_get(b, i, &f));
        if (f.kind == F_RESTORE) {
            CN_TRY(rx_vec_set(&b->stack, keep++, &f));
        }
    }
    b->top = keep;
    return CN_OK;
}

static cn_status bt_unwind(struct bt *b, uint64_t idx)
{
    while (b->top > idx) {
        struct bt_frame f;
        CN_TRY(bt_get(b, --b->top, &f));
        if (f.kind == F_RESTORE) CN_TRY(rx_vec_set(&b->run->rx->caps, f.pos, &f.val));
    }
    return CN_OK;
}

static cn_status backref(struct bt *b, const struct rx_insn *in, uint64_t *pos, bool *ok)
{
    uint64_t start = 0, end = 0;
    CN_TRY(caps_get(b, 2ull * in->a, &start));
    CN_TRY(caps_get(b, 2ull * in->a + 1, &end));
    *ok = true;
    if (start == 0 || end == 0) {
        *ok = (in->flags & RXF_UNSET_EMPTY) != 0;
        return CN_OK;
    }
    uint64_t at = start - 1, stop = end - 1;
    while (*ok && at < stop) {
        CN_TRY(tick(b->run->rx));
        uint32_t want = 0, want_n = 0, got = 0, got_n = 0;
        CN_TRY(in_cp(b->run, at, &want, &want_n));
        CN_TRY(in_cp(b->run, *pos, &got, &got_n));
        *ok = got_n > 0 && fold_key(got, in->flags) == fold_key(want, in->flags);
        at += want_n;
        *pos += got_n;
    }
    return CN_OK;
}

static cn_status look_enter(struct bt *b, uint64_t at, const struct rx_insn *in, uint64_t *pc, uint64_t *pos, bool *ok)
{
    struct bt_frame bar = {.kind = F_BARRIER, .pc = at, .pos = *pos, .val = *pos, .prev = b->barrier};
    *ok = true;
    if (in->a == RXL_BEHIND || in->a == RXL_NOT_BEHIND) {
        struct rx_insn end;
        CN_TRY(rx_vec_get(&b->run->rx->code, in->z, &end));
        uint64_t start = *pos;
        bool reachable = true;
        for (uint64_t k = 0; k < end.x && reachable; k++) {
            uint32_t cp = 0, n = 0;
            CN_TRY(tick(b->run->rx));
            CN_TRY(in_cp_before(b->run, start, &cp, &n));
            if (n == 0)
                reachable = false;
            else
                start -= n;
        }
        if (!reachable) {
            *ok = in->a == RXL_NOT_BEHIND;
            *pc = in->y;
            return CN_OK;
        }
        bar.val = start;
        bar.aux = end.x;
        CN_TRY(bt_push(b, &bar));
        b->barrier = b->top;
        *pc = in->x;
        *pos = start;
        return CN_OK;
    }
    CN_TRY(bt_push(b, &bar));
    b->barrier = b->top;
    *pc = in->x;
    return CN_OK;
}

static cn_status look_end(struct bt *b, uint64_t *pc, uint64_t *pos, bool *ok)
{
    uint64_t idx = b->barrier - 1;
    struct bt_frame bar;
    CN_TRY(bt_get(b, idx, &bar));
    struct rx_insn look;
    CN_TRY(rx_vec_get(&b->run->rx->code, bar.pc, &look));
    bool behind = look.a == RXL_BEHIND || look.a == RXL_NOT_BEHIND;
    bool negative = look.a == RXL_NOT_AHEAD || look.a == RXL_NOT_BEHIND;
    *ok = !behind || *pos == bar.pos;
    if (!*ok) return CN_OK;
    if (negative) {
        CN_TRY(bt_unwind(b, idx));
        b->barrier = bar.prev;
        *ok = false;
        return CN_OK;
    }
    CN_TRY(bt_cut(b, idx));
    b->barrier = bar.prev;
    if (look.a == RXL_AHEAD || behind) *pos = bar.pos;
    *pc = look.y;
    return CN_OK;
}

static cn_status bt_fail(struct bt *b, uint64_t *pc, uint64_t *pos, bool *done)
{
    *done = false;
    while (b->top > 0) {
        struct bt_frame f;
        CN_TRY(bt_get(b, --b->top, &f));
        if (f.kind == F_RESTORE) {
            CN_TRY(rx_vec_set(&b->run->rx->caps, f.pos, &f.val));
            continue;
        }
        if (f.kind == F_ALT) {
            *pc = f.pc;
            *pos = f.pos;
            return CN_OK;
        }
        b->barrier = f.prev;
        struct rx_insn look;
        CN_TRY(rx_vec_get(&b->run->rx->code, f.pc, &look));
        if (look.a == RXL_NOT_AHEAD) {
            *pc = look.y;
            *pos = f.pos;
            return CN_OK;
        }
        if (look.a == RXL_BEHIND || look.a == RXL_NOT_BEHIND) {
            struct rx_insn end;
            CN_TRY(rx_vec_get(&b->run->rx->code, look.z, &end));
            if (f.aux < end.y) {
                uint32_t cp = 0, n = 0;
                CN_TRY(in_cp_before(b->run, f.val, &cp, &n));
                if (n > 0) {
                    struct bt_frame next = f;
                    next.val = f.val - n;
                    next.aux = f.aux + 1;
                    CN_TRY(bt_push(b, &next));
                    b->barrier = b->top;
                    *pc = look.x;
                    *pos = next.val;
                    return CN_OK;
                }
            }
            if (look.a == RXL_NOT_BEHIND) {
                *pc = look.y;
                *pos = f.pos;
                return CN_OK;
            }
        }
    }
    *done = true;
    return CN_OK;
}

static cn_status bt_run(struct bt *b, uint64_t start, bool *found)
{
    struct exec_regex *rx = b->run->rx;
    uint64_t pc = 0, pos = start;
    for (;;) {
        CN_TRY(tick(rx));
        struct rx_insn in;
        CN_TRY(rx_vec_get(&rx->code, pc, &in));
        bool ok = true;
        switch (in.op) {
        case RX_CHAR:
        case RX_CLASS: {
            uint32_t cp = 0, n = 0;
            CN_TRY(in_cp(b->run, pos, &cp, &n));
            ok = n > 0;
            if (ok) CN_TRY(consumes(b->run, &in, cp, &ok));
            if (ok) pos += n;
            pc = in.x;
            break;
        }
        case RX_SPLIT: {
            if (in.flags & RXF_MEMO) {
                bool visited = false;
                CN_TRY(memo_visit(b, in.a, pos, &visited));
                if (visited) {
                    ok = false;
                    break;
                }
            }
            struct bt_frame alt = {.kind = F_ALT, .pc = in.y, .pos = pos};
            CN_TRY(bt_push(b, &alt));
            pc = in.x;
            break;
        }
        case RX_JMP: pc = in.x; break;
        case RX_SAVE:
            CN_TRY(slot_set(b, in.a, pos + 1));
            pc = in.x;
            break;
        case RX_MARK:
            CN_TRY(slot_set(b, 2ull * rx->n_groups + in.a, pos + 1));
            pc = in.x;
            break;
        case RX_CHECK: {
            uint64_t mark = 0;
            CN_TRY(caps_get(b, 2ull * rx->n_groups + in.a, &mark));
            pc = mark == pos + 1 ? in.y : in.x;
            break;
        }
        case RX_ASSERT:
            CN_TRY(assert_holds(b->run, pos, in.a, &ok));
            pc = in.x;
            break;
        case RX_BACKREF:
            CN_TRY(backref(b, &in, &pos, &ok));
            pc = in.x;
            break;
        case RX_LOOK: CN_TRY(look_enter(b, pc, &in, &pc, &pos, &ok)); break;
        case RX_LOOK_END: CN_TRY(look_end(b, &pc, &pos, &ok)); break;
        case RX_MATCH:
            ok = b->run->mode == EXEC_REGEX_SEARCH || pos == b->run->len;
            if (ok) {
                *found = true;
                return CN_OK;
            }
            break;
        default: return CN_ERR_INTERNAL;
        }
        if (!ok) {
            bool done = false;
            CN_TRY(bt_fail(b, &pc, &pos, &done));
            if (done) return CN_OK;
        }
    }
}

static cn_status bt_find(struct rx_run *run, uint64_t from, bool *found)
{
    struct exec_regex *rx = run->rx;
    struct bt b;
    memset(&b, 0, sizeof b);
    b.run = run;
    uint64_t bits = rx->n_memo_rows * (run->len + 1);
    rx_vec_open(&b.stack, &rx->mem, sizeof(struct bt_frame), 64);
    rx_vec_open(&b.memo, &rx->mem, sizeof(uint64_t), (bits + 63) / 64);
    cn_status status = CN_OK;
    for (uint64_t start = from;;) {
        b.top = 0;
        b.barrier = 0;
        status = bt_run(&b, start, found);
        if (status != CN_OK || *found || run->mode == EXEC_REGEX_FULL || start >= run->len) break;
        uint32_t cp = 0, n = 0;
        status = in_cp(run, start, &cp, &n);
        if (status != CN_OK || n == 0) break;
        start += n;
    }
    rx_vec_close(&b.stack);
    rx_vec_close(&b.memo);
    return status;
}

static uint32_t letters_mask(uint8_t letter)
{
    uint32_t mask = 0;
    uint8_t two[2] = {letter, 'a'};
    for (uint32_t c = 'a'; c <= 'z'; c++) {
        two[1] = (uint8_t)c;
        int idx = base_ucd_category_find(two, 2);
        if (idx >= 0 && idx < 32) mask |= 1u << idx;
    }
    return mask;
}

static uint32_t category_bit(const char *two)
{
    int idx = base_ucd_category_find((const uint8_t *)two, 2);
    return idx >= 0 && idx < 32 ? 1u << idx : 0u;
}

static uint32_t word_mask_unicode(void)
{
    return letters_mask('M') | category_bit("Nd") | category_bit("Pc");
}

static uint32_t word_mask(uint8_t dialect)
{
    if (dialect == EXEC_REGEX_XPATH) return letters_mask('P') | letters_mask('Z') | letters_mask('C');
    uint8_t nd[2] = {'N', 'd'};
    int idx = base_ucd_category_find(nd, 2);
    return letters_mask('L') | letters_mask('M') | (idx >= 0 && idx < 32 ? 1u << idx : 0u);
}

cn_status exec_regex_find(struct exec_regex *rx, const struct fn_text *subject, uint64_t from, uint8_t mode,
                          bool groups, bool *found)
{
    *found = false;
    rx->from = from;
    rx->steps = 0;
    rx->mem.used = (uint32_t)rx->mark;
    rx_vec_close(&rx->caps);
    rx_vec_open(&rx->caps, &rx->mem, sizeof(uint64_t), 2ull * rx->n_groups + rx->n_regs);
    struct rx_run run;
    memset(&run, 0, sizeof run);
    run.rx = rx;
    run.len = subject->len;
    run.mode = mode;
    run.in.text = subject;
    rx_vec_open(&run.cls_stack, &rx->mem, 1, 64);
    run.word_negated = rx->dialect == EXEC_REGEX_XPATH;
    run.word_mask_u = word_mask_unicode();
    run.word_mask = word_mask(rx->dialect);
    cn_status status = CN_OK;
    if (rx->backtrack)
        status = bt_find(&run, from, found);
    else
        status = pike_find(&run, from, groups, found);
    rx_vec_close(&run.cls_stack);
    return status;
}

cn_status exec_regex_group(struct exec_regex *rx, uint32_t group, uint64_t *start, uint64_t *end, bool *set)
{
    uint64_t low = 0, high = 0;
    *start = 0;
    *end = 0;
    *set = false;
    if (group >= rx->n_groups) return CN_OK;
    CN_TRY(rx_vec_get(&rx->caps, 2ull * group, &low));
    CN_TRY(rx_vec_get(&rx->caps, 2ull * group + 1, &high));
    *set = low > 0 && high > 0;
    if (*set) {
        *start = low - 1;
        *end = high - 1;
    }
    return CN_OK;
}

/* A compiled program a statement keeps for its later rows, at the start of the slab its program is in; its pattern and
 * flags follow it. */
struct exec_regex_kept {
    struct exec_regex rx;
    struct exec_regex_kept *next;
    uint32_t n_pattern, n_flags;
    uint8_t text[];
};
enum : uint32_t { KEPT_MAX = 4, KEPT_TEXT = 4096 };

static void kept_close(struct exec_regex_kept *kept)
{
    struct run_ctx *run = kept->rx.mem.run;
    struct exec_regex rx = kept->rx; // the struct goes with its slab
    exec_regex_close(&rx);
    (void)mem_grant_shrink(run->runtime, run->account, 1);
}

void exec_regexes_close(struct exec_regex_kept *kept)
{
    while (kept != nullptr) {
        struct exec_regex_kept *next = kept->next;
        kept_close(kept);
        kept = next;
    }
}

static bool kept_is(const struct exec_regex_kept *kept, uint8_t dialect, const struct fn_text *pattern,
                    const struct fn_text *flags)
{
    const uint64_t n_flags = flags == nullptr ? 0 : flags->len;
    return kept->rx.dialect == dialect && kept->n_pattern == pattern->len && kept->n_flags == n_flags &&
           (pattern->len == 0 || memcmp(kept->text, pattern->bytes, pattern->len) == 0) &&
           (n_flags == 0 || memcmp(kept->text + pattern->len, flags->bytes, n_flags) == 0);
}

/* The program of a pattern: one the statement keeps, or a new one, kept when the grant has a slab for it; else in own,
 * which the caller closes. */
static cn_status regex_open(struct exec_ctx *ctx, uint8_t dialect, const struct fn_text *pattern,
                            const struct fn_text *flags, bool quiet, struct exec_regex *own, struct exec_regex **out)
{
    struct run_ctx *run = &ctx->run;
    struct exec_regex_kept **list = ctx->stmt == nullptr ? nullptr : exec_regexes(ctx->stmt);
    const uint64_t n_flags = flags == nullptr ? 0 : flags->len;
    memset(own, 0, sizeof *own);
    *out = own;
    if (list == nullptr || pattern->large || (flags != nullptr && flags->large) || pattern->len > KEPT_TEXT ||
        n_flags > KEPT_TEXT)
        return exec_regex_compile_in(ctx, dialect, pattern, flags, own, quiet);
    uint32_t n = 0;
    struct exec_regex_kept **last = list;
    for (struct exec_regex_kept *kept = *list; kept != nullptr; kept = kept->next, n++) {
        if (kept_is(kept, dialect, pattern, flags)) {
            *out = &kept->rx;
            return CN_OK;
        }
        if (kept->next != nullptr) last = &kept->next;
    }
    if (n == KEPT_MAX) {
        kept_close(*last);
        *last = nullptr;
    }
    mem_slab slab;
    if (!mem_grant_grow(run->runtime, run->account, 1))
        return exec_regex_compile_in(ctx, dialect, pattern, flags, own, quiet);
    if (mem_slab_get(run->runtime, run->account, &slab) != CN_OK) {
        (void)mem_grant_shrink(run->runtime, run->account, 1);
        return exec_regex_compile_in(ctx, dialect, pattern, flags, own, quiet);
    }
    struct exec_regex_kept *kept = slab.ptr;
    const uint32_t used = (uint32_t)(sizeof *kept + pattern->len + n_flags);
    *kept = (struct exec_regex_kept){.n_pattern = (uint32_t)pattern->len, .n_flags = (uint32_t)n_flags};
    kept->rx.mem = (struct rx_mem){.run = run, .slab = slab, .used = (used + 7) & ~7u};
    if (pattern->len != 0) memcpy(kept->text, pattern->bytes, pattern->len);
    if (n_flags != 0) memcpy(kept->text + pattern->len, flags->bytes, n_flags);
    cn_status status = exec_regex_compile_in(ctx, dialect, pattern, flags, &kept->rx, quiet);
    if (status != CN_OK) {
        kept_close(kept);
        return status;
    }
    kept->next = *list;
    *list = kept;
    *out = &kept->rx;
    return CN_OK;
}

cn_status exec_regex_test(struct exec_ctx *ctx, uint8_t dialect, const struct fn_text *pattern,
                          const struct fn_text *flags, const struct fn_text *subject, uint8_t mode, bool quiet,
                          bool *found)
{
    struct exec_regex own, *rx = nullptr;
    cn_status status = regex_open(ctx, dialect, pattern, flags, quiet, &own, &rx);
    if (status == CN_OK) status = exec_regex_find(rx, subject, 0, mode, false, found);
    exec_regex_close(&own);
    return status;
}

static cn_status replacement_add(struct exec_regex *rx, const struct fn_text *subject, const struct fn_text *repl,
                                 struct fn_out *result, bool *failed)
{
    struct fn_cps cps;
    uint32_t cp = 0, len = 0;
    fn_cps_open(&cps, repl, 0);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_cps_next(&cps, &cp, &len)) == CN_OK) {
        uint64_t before = cps.pos - len;
        if (cp != '$' && cp != '\\') {
            CN_TRY(fn_text_copy(result, repl, before, cps.pos));
            continue;
        }
        uint32_t next = 0, next_len = 0;
        status = fn_cps_next(&cps, &next, &next_len);
        if (status == CN_EOF) {
            *failed = true;
            return CN_OK;
        }
        CN_TRY(status);
        if (cp == '\\') {
            if (next != '\\' && next != '$') {
                *failed = true;
                return CN_OK;
            }
            CN_TRY(fn_text_copy(result, repl, cps.pos - next_len, cps.pos));
            continue;
        }
        if (next < '0' || next > '9' || next - '0' >= rx->n_groups) {
            *failed = true;
            return CN_OK;
        }
        uint64_t start = 0, end = 0;
        bool set = false;
        CN_TRY(exec_regex_group(rx, next - '0', &start, &end, &set));
        if (set) CN_TRY(fn_text_copy(result, subject, start, end));
    }
    return status == CN_EOF ? CN_OK : status;
}

cn_status exec_regex_replace(struct exec_ctx *ctx, const struct fn_text *pattern, const struct fn_text *flags,
                             const struct fn_text *subject, const struct fn_text *replacement, struct fn_out *result,
                             bool quiet, bool *failed)
{
    struct exec_regex own, *rx = nullptr;
    *failed = false;
    cn_status status = regex_open(ctx, EXEC_REGEX_XPATH, pattern, flags, quiet, &own, &rx);
    uint64_t from = 0, copied = 0;
    while (status == CN_OK && !*failed) {
        bool found = false;
        status = exec_regex_find(rx, subject, from, EXEC_REGEX_SEARCH, true, &found);
        if (status != CN_OK || !found) break;
        uint64_t start = 0, end = 0;
        bool set = false;
        status = exec_regex_group(rx, 0, &start, &end, &set);
        if (status != CN_OK) break;
        if (end == start) {
            *failed = true;
            break;
        }
        status = fn_text_copy(result, subject, copied, start);
        if (status == CN_OK) status = replacement_add(rx, subject, replacement, result, failed);
        copied = end;
        from = end;
    }
    if (status == CN_OK && !*failed) status = fn_text_copy(result, subject, copied, subject->len);
    exec_regex_close(&own);
    return status;
}

void exec_regex_close(struct exec_regex *rx)
{
    rx_vec_close(&rx->code);
    rx_vec_close(&rx->cls);
    rx_vec_close(&rx->ranges);
    rx_vec_close(&rx->caps);
    rx_mem_close(&rx->mem);
    *rx = (struct exec_regex){0};
}
