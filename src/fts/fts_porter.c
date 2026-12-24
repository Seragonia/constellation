/*
** The author disclaims copyright to this source code.  In place of
** a legal notice, here is a blessing:
**
**    May you do good and not evil.
**    May you find forgiveness for yourself and forgive others.
**    May you share freely, never taking more than you give.
**
** Modified by the Constellation project: the Porter stemmer of SQLite's ext/fts5/fts5_tokenize.c (sqlite 5af112c),
** with the generated steps written as rule tables that keep their order and conditions.
*/
#include "fts_internal.h"

static bool is_vowel(uint8_t letter, bool y_is_vowel)
{
    return letter == 'a' || letter == 'e' || letter == 'i' || letter == 'o' || letter == 'u' ||
           (y_is_vowel && letter == 'y');
}

/* Length of the first vowel-consonant sequence of stem[0, n) plus one, or 0 when there is none. */
static uint32_t gobble_vc(const uint8_t *stem, uint32_t n, bool prev_consonant)
{
    bool consonant = prev_consonant;
    uint32_t i = 0;
    for (; i < n; i++) {
        consonant = !is_vowel(stem[i], consonant);
        if (!consonant) break;
    }
    for (i++; i < n; i++) {
        consonant = !is_vowel(stem[i], consonant);
        if (consonant) return i + 1;
    }
    return 0;
}

static bool m_gt0(const uint8_t *stem, uint32_t n)
{
    return gobble_vc(stem, n, false) != 0;
}

static bool m_gt1(const uint8_t *stem, uint32_t n)
{
    uint32_t first = gobble_vc(stem, n, false);
    return first != 0 && gobble_vc(stem + first, n - first, true) != 0;
}

static bool m_eq1(const uint8_t *stem, uint32_t n)
{
    uint32_t first = gobble_vc(stem, n, false);
    return first != 0 && gobble_vc(stem + first, n - first, true) == 0;
}

/* (*o): the stem ends consonant-vowel-consonant, and the last consonant is not w, x or y. */
static bool o_star(const uint8_t *stem, uint32_t n)
{
    uint8_t last = stem[n - 1];
    if (last == 'w' || last == 'x' || last == 'y') return false;
    uint32_t mask = 0;
    bool consonant = false;
    for (uint32_t i = 0; i < n; i++) {
        consonant = !is_vowel(stem[i], consonant);
        mask = (mask << 1 | consonant) & 7;
    }
    return mask == 5;
}

static bool m_gt1_s_or_t(const uint8_t *stem, uint32_t n)
{
    return (stem[n - 1] == 's' || stem[n - 1] == 't') && m_gt1(stem, n);
}

static bool has_vowel(const uint8_t *stem, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (is_vowel(stem[i], i > 0)) return true;
    return false;
}

static bool always(const uint8_t *, uint32_t)
{
    return true;
}

struct porter_rule {
    const char *suffix;
    const char *output;
    bool (*condition)(const uint8_t *stem, uint32_t n);
};

/* The first rule whose suffix ends a longer word decides: its output replaces the suffix when the condition holds for
 * what precedes it. Returns the rule that was applied, or nullptr. */
static const struct porter_rule *apply(uint8_t *buf, uint32_t *len, const struct porter_rule *rules)
{
    for (const struct porter_rule *rule = rules; rule->suffix != nullptr; rule++) {
        uint32_t suffix_len = (uint32_t)strlen(rule->suffix);
        if (*len <= suffix_len || memcmp(buf + *len - suffix_len, rule->suffix, suffix_len) != 0) continue;
        uint32_t stem = *len - suffix_len;
        if (!rule->condition(buf, stem)) return nullptr;
        uint32_t output_len = (uint32_t)strlen(rule->output);
        memcpy(buf + stem, rule->output, output_len);
        *len = stem + output_len;
        return rule;
    }
    return nullptr;
}

static const struct porter_rule step1b[] = {
    {"eed", "ee", m_gt0}, {"ed", "", has_vowel}, {"ing", "", has_vowel}, {nullptr, nullptr, nullptr}};
static const struct porter_rule step1b2[] = {
    {"at", "ate", always}, {"bl", "ble", always}, {"iz", "ize", always}, {nullptr, nullptr, nullptr}};
static const struct porter_rule step2[] = {
    {"ational", "ate", m_gt0}, {"tional", "tion", m_gt0},  {"enci", "ence", m_gt0}, {"anci", "ance", m_gt0},
    {"izer", "ize", m_gt0},    {"logi", "log", m_gt0},     {"bli", "ble", m_gt0},   {"alli", "al", m_gt0},
    {"entli", "ent", m_gt0},   {"eli", "e", m_gt0},        {"ousli", "ous", m_gt0}, {"ization", "ize", m_gt0},
    {"ation", "ate", m_gt0},   {"ator", "ate", m_gt0},     {"alism", "al", m_gt0},  {"iveness", "ive", m_gt0},
    {"fulness", "ful", m_gt0}, {"ousness", "ous", m_gt0},  {"aliti", "al", m_gt0},  {"iviti", "ive", m_gt0},
    {"biliti", "ble", m_gt0},  {nullptr, nullptr, nullptr}};
static const struct porter_rule step3[] = {{"ical", "ic", m_gt0},  {"ness", "", m_gt0},        {"icate", "ic", m_gt0},
                                           {"iciti", "ic", m_gt0}, {"ful", "", m_gt0},         {"ative", "", m_gt0},
                                           {"alize", "al", m_gt0}, {nullptr, nullptr, nullptr}};
static const struct porter_rule step4[] = {
    {"al", "", m_gt1},    {"ance", "", m_gt1}, {"ence", "", m_gt1}, {"er", "", m_gt1},
    {"ic", "", m_gt1},    {"able", "", m_gt1}, {"ible", "", m_gt1}, {"ant", "", m_gt1},
    {"ement", "", m_gt1}, {"ment", "", m_gt1}, {"ent", "", m_gt1},  {"ion", "", m_gt1_s_or_t},
    {"ou", "", m_gt1},    {"ism", "", m_gt1},  {"ate", "", m_gt1},  {"iti", "", m_gt1},
    {"ous", "", m_gt1},   {"ive", "", m_gt1},  {"ize", "", m_gt1},  {nullptr, nullptr, nullptr}};

static void step1a(const uint8_t *buf, uint32_t *len)
{
    uint32_t n = *len;
    if (buf[n - 1] != 's') return;
    if (buf[n - 2] == 'e')
        *len = (n > 4 && buf[n - 4] == 's' && buf[n - 3] == 's') || (n > 3 && buf[n - 3] == 'i') ? n - 2 : n - 1;
    else if (buf[n - 2] != 's')
        *len = n - 1;
}

void fts_porter_stem(uint8_t *buf, uint32_t *len)
{
    if (*len < FTS_PORTER_MIN || *len > FTS_PORTER_MAX) return;
    step1a(buf, len);
    uint32_t n = *len;
    // Only the removal of "ed" or "ing" leads to the next step; "eed" to "ee" does not.
    const struct porter_rule *removed = apply(buf, &n, step1b);
    if (removed != nullptr && removed->output[0] == 0 && apply(buf, &n, step1b2) == nullptr) {
        uint8_t last = buf[n - 1];
        if (last < 0x80 && !is_vowel(last, false) && last != 'l' && last != 's' && last != 'z' && n > 1 &&
            last == buf[n - 2])
            n--;
        else if (m_eq1(buf, n) && o_star(buf, n))
            buf[n++] = 'e';
    }
    if (buf[n - 1] == 'y' && has_vowel(buf, n - 1)) buf[n - 1] = 'i';
    (void)apply(buf, &n, step2);
    (void)apply(buf, &n, step3);
    (void)apply(buf, &n, step4);
    if (buf[n - 1] == 'e' && (m_gt1(buf, n - 1) || (m_eq1(buf, n - 1) && !o_star(buf, n - 1)))) n--;
    if (n > 1 && buf[n - 1] == 'l' && buf[n - 2] == 'l' && m_gt1(buf, n - 1)) n--;
    *len = n;
}
