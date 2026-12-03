#include "exec_internal.h"

/* MD5 (RFC 1321), SHA-1 and the SHA-2 family (FIPS 180-4) for SPARQL's hash functions, fed in pieces. */

static uint32_t rol32(uint32_t word, uint32_t bits)
{
    return word << bits | word >> (32 - bits);
}

static uint32_t ror32(uint32_t word, uint32_t bits)
{
    return word >> bits | word << (32 - bits);
}

static uint64_t ror64(uint64_t word, uint32_t bits)
{
    return word >> bits | word << (64 - bits);
}

static uint32_t be32(const uint8_t *src)
{
    return (uint32_t)src[0] << 24 | (uint32_t)src[1] << 16 | (uint32_t)src[2] << 8 | src[3];
}

static uint64_t be64(const uint8_t *src)
{
    return (uint64_t)be32(src) << 32 | be32(src + 4);
}

static uint32_t le32(const uint8_t *src)
{
    return (uint32_t)src[3] << 24 | (uint32_t)src[2] << 16 | (uint32_t)src[1] << 8 | src[0];
}

static const uint32_t md5_k[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
static const uint8_t md5_r[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};

/* The registers are a, b, c, d (and e for SHA-1) in the specifications' order. */
static void md5_block(uint32_t *state, const uint8_t *block)
{
    uint32_t msg[16], reg[4];
    for (size_t i = 0; i < 16; i++) msg[i] = le32(block + 4 * i);
    memcpy(reg, state, sizeof reg);
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t mix = 0, idx = 0;
        if (i < 16) {
            mix = (reg[1] & reg[2]) | (~reg[1] & reg[3]);
            idx = i;
        } else if (i < 32) {
            mix = (reg[3] & reg[1]) | (~reg[3] & reg[2]);
            idx = (5 * i + 1) % 16;
        } else if (i < 48) {
            mix = reg[1] ^ reg[2] ^ reg[3];
            idx = (3 * i + 5) % 16;
        } else {
            mix = reg[2] ^ (reg[1] | ~reg[3]);
            idx = (7 * i) % 16;
        }
        uint32_t next = reg[3];
        reg[3] = reg[2];
        reg[2] = reg[1];
        reg[1] += rol32(reg[0] + mix + md5_k[i] + msg[idx], md5_r[i / 16 * 4 + i % 4]);
        reg[0] = next;
    }
    for (uint32_t i = 0; i < 4; i++) state[i] += reg[i];
}

static void sha1_block(uint32_t *state, const uint8_t *block)
{
    uint32_t sched[80], reg[5];
    for (size_t i = 0; i < 16; i++) sched[i] = be32(block + 4 * i);
    for (uint32_t i = 16; i < 80; i++) sched[i] = rol32(sched[i - 3] ^ sched[i - 8] ^ sched[i - 14] ^ sched[i - 16], 1);
    memcpy(reg, state, sizeof reg);
    for (uint32_t i = 0; i < 80; i++) {
        uint32_t mix = i < 20              ? (reg[1] & reg[2]) | (~reg[1] & reg[3])
                       : i < 40 || i >= 60 ? reg[1] ^ reg[2] ^ reg[3]
                                           : (reg[1] & reg[2]) | (reg[1] & reg[3]) | (reg[2] & reg[3]);
        uint32_t key = i < 20 ? 0x5a827999 : i < 40 ? 0x6ed9eba1 : i < 60 ? 0x8f1bbcdc : 0xca62c1d6;
        uint32_t tmp = rol32(reg[0], 5) + mix + reg[4] + key + sched[i];
        memmove(reg + 1, reg, 4 * sizeof reg[0]);
        reg[2] = rol32(reg[2], 30);
        reg[0] = tmp;
    }
    for (uint32_t i = 0; i < 5; i++) state[i] += reg[i];
}

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static void sha256_block(uint32_t *state, const uint8_t *block)
{
    uint32_t sched[64], reg[8];
    for (size_t i = 0; i < 16; i++) sched[i] = be32(block + 4 * i);
    for (uint32_t i = 16; i < 64; i++) {
        uint32_t sig0 = ror32(sched[i - 15], 7) ^ ror32(sched[i - 15], 18) ^ sched[i - 15] >> 3;
        uint32_t sig1 = ror32(sched[i - 2], 17) ^ ror32(sched[i - 2], 19) ^ sched[i - 2] >> 10;
        sched[i] = sched[i - 16] + sig0 + sched[i - 7] + sig1;
    }
    memcpy(reg, state, sizeof reg);
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t sum1 = ror32(reg[4], 6) ^ ror32(reg[4], 11) ^ ror32(reg[4], 25);
        uint32_t tmp1 = reg[7] + sum1 + ((reg[4] & reg[5]) ^ (~reg[4] & reg[6])) + sha256_k[i] + sched[i];
        uint32_t sum0 = ror32(reg[0], 2) ^ ror32(reg[0], 13) ^ ror32(reg[0], 22);
        uint32_t tmp2 = sum0 + ((reg[0] & reg[1]) ^ (reg[0] & reg[2]) ^ (reg[1] & reg[2]));
        memmove(reg + 1, reg, 7 * sizeof reg[0]);
        reg[4] += tmp1;
        reg[0] = tmp1 + tmp2;
    }
    for (uint32_t i = 0; i < 8; i++) state[i] += reg[i];
}

static const uint64_t sha512_k[80] = {
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc, 0x3956c25bf348b538,
    0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242, 0x12835b0145706fbe,
    0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2, 0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235,
    0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
    0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5, 0x983e5152ee66dfab,
    0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
    0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed,
    0x53380d139d95b3df, 0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
    0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218,
    0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8, 0x19a4c116b8d2d0c8, 0x1e376c085141ab53,
    0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373,
    0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b, 0xca273eceea26619c,
    0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba, 0x0a637dc5a2c898a6,
    0x113f9804bef90dae, 0x1b710b35131c471b, 0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc,
    0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817};

static void sha512_block(uint64_t *state, const uint8_t *block)
{
    uint64_t sched[80], reg[8];
    for (size_t i = 0; i < 16; i++) sched[i] = be64(block + 8 * i);
    for (uint32_t i = 16; i < 80; i++) {
        uint64_t sig0 = ror64(sched[i - 15], 1) ^ ror64(sched[i - 15], 8) ^ sched[i - 15] >> 7;
        uint64_t sig1 = ror64(sched[i - 2], 19) ^ ror64(sched[i - 2], 61) ^ sched[i - 2] >> 6;
        sched[i] = sched[i - 16] + sig0 + sched[i - 7] + sig1;
    }
    memcpy(reg, state, sizeof reg);
    for (uint32_t i = 0; i < 80; i++) {
        uint64_t sum1 = ror64(reg[4], 14) ^ ror64(reg[4], 18) ^ ror64(reg[4], 41);
        uint64_t tmp1 = reg[7] + sum1 + ((reg[4] & reg[5]) ^ (~reg[4] & reg[6])) + sha512_k[i] + sched[i];
        uint64_t sum0 = ror64(reg[0], 28) ^ ror64(reg[0], 34) ^ ror64(reg[0], 39);
        uint64_t tmp2 = sum0 + ((reg[0] & reg[1]) ^ (reg[0] & reg[2]) ^ (reg[1] & reg[2]));
        memmove(reg + 1, reg, 7 * sizeof reg[0]);
        reg[4] += tmp1;
        reg[0] = tmp1 + tmp2;
    }
    for (uint32_t i = 0; i < 8; i++) state[i] += reg[i];
}

static void block(struct fn_hash *hash, const uint8_t *bytes)
{
    switch (hash->kind) {
    case FN_MD5: md5_block(hash->h32, bytes); break;
    case FN_SHA1: sha1_block(hash->h32, bytes); break;
    case FN_SHA256: sha256_block(hash->h32, bytes); break;
    default: sha512_block(hash->h64, bytes); break;
    }
}

static uint32_t block_size(const struct fn_hash *hash)
{
    return hash->kind >= FN_SHA384 ? 128 : 64;
}

void fn_hash_init(struct fn_hash *hash, uint8_t kind)
{
    static const uint32_t md5_h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    static const uint32_t sha1_h[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    static const uint32_t sha256_h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    static const uint64_t sha384_h[8] = {0xcbbb9d5dc1059ed8, 0x629a292a367cd507, 0x9159015a3070dd17,
                                         0x152fecd8f70e5939, 0x67332667ffc00b31, 0x8eb44a8768581511,
                                         0xdb0c2e0d64f98fa7, 0x47b5481dbefa4fa4};
    static const uint64_t sha512_h[8] = {0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b,
                                         0xa54ff53a5f1d36f1, 0x510e527fade682d1, 0x9b05688c2b3e6c1f,
                                         0x1f83d9abfb41bd6b, 0x5be0cd19137e2179};
    *hash = (struct fn_hash){.kind = kind};
    switch (kind) {
    case FN_MD5: memcpy(hash->h32, md5_h, sizeof md5_h); break;
    case FN_SHA1: memcpy(hash->h32, sha1_h, sizeof sha1_h); break;
    case FN_SHA256: memcpy(hash->h32, sha256_h, sizeof sha256_h); break;
    case FN_SHA384: memcpy(hash->h64, sha384_h, sizeof sha384_h); break;
    default: memcpy(hash->h64, sha512_h, sizeof sha512_h); break;
    }
}

void fn_hash_add(struct fn_hash *hash, const uint8_t *bytes, uint64_t n)
{
    uint32_t size = block_size(hash);
    hash->total += n;
    while (n > 0) {
        uint32_t take = size - hash->used < n ? size - hash->used : (uint32_t)n;
        memcpy(hash->pending + hash->used, bytes, take);
        hash->used += take;
        bytes += take;
        n -= take;
        if (hash->used == size) {
            block(hash, hash->pending);
            hash->used = 0;
        }
    }
}

uint32_t fn_hash_end(struct fn_hash *hash, uint8_t *digest)
{
    uint32_t size = block_size(hash), tail = size / 8;
    uint64_t bits = hash->total * 8;
    uint8_t pad[144] = {0x80};
    uint32_t n = size - hash->used;
    n += n <= tail ? size : 0;
    uint8_t *length = pad + n - 8;
    for (uint32_t i = 0; i < 8; i++)
        length[i] = hash->kind == FN_MD5 ? (uint8_t)(bits >> (8 * i)) : (uint8_t)(bits >> (56 - 8 * i));
    fn_hash_add(hash, pad, n);
    static const uint8_t sizes[] = {16, 20, 32, 48, 64};
    uint32_t len = sizes[hash->kind];
    for (uint32_t i = 0; i < len; i++) {
        if (hash->kind == FN_MD5)
            digest[i] = (uint8_t)(hash->h32[i / 4] >> (8 * (i % 4)));
        else if (hash->kind <= FN_SHA256)
            digest[i] = (uint8_t)(hash->h32[i / 4] >> (24 - 8 * (i % 4)));
        else
            digest[i] = (uint8_t)(hash->h64[i / 8] >> (56 - 8 * (i % 8)));
    }
    return len;
}
