/*
 * net_proto.c - see net_proto.h.
 */
#include "net_proto.h"

#include <string.h>

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }
static uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

/* magic 4, version 1, type 1, flags 1, pad 1, session 8, seq 4 */
size_t net_put_hdr(uint8_t *out, size_t cap, const struct net_hdr *h)
{
    if (cap < NET_HDR_BYTES)
        return 0;
    put32(out, NET_MAGIC);
    out[4] = (uint8_t)NET_PROTO_VERSION;
    out[5] = h->type;
    out[6] = h->flags;
    out[7] = 0;
    put64(out + 8, h->session);
    put32(out + 16, h->seq);
    return NET_HDR_BYTES;
}

int net_get_hdr(const uint8_t *in, size_t len, struct net_hdr *h)
{
    if (len < NET_HDR_BYTES || get32(in) != NET_MAGIC || in[4] != NET_PROTO_VERSION)
        return -1;
    if (in[5] == 0 || in[5] >= NET_T_COUNT)
        return -1;
    h->type = in[5];
    h->flags = in[6];
    h->session = get64(in + 8);
    h->seq = get32(in + 16);
    return 0;
}

/* first 4, n 1, n states, ack 4, window 4, hash 8 */
size_t net_enc_input(uint8_t *out, size_t cap, const struct net_hdr *h,
                     const struct net_input *in)
{
    size_t need, o;

    if (in->n < 1 || in->n > NET_HISTORY)
        return 0;
    need = NET_HDR_BYTES + 5 + (size_t)in->n * NET_PAD_BYTES + 24;
    if (cap < need || !net_put_hdr(out, cap, h))
        return 0;
    o = NET_HDR_BYTES;
    put32(out + o, in->first);
    out[o + 4] = in->n;
    o += 5;
    memcpy(out + o, in->states, (size_t)in->n * NET_PAD_BYTES);
    o += (size_t)in->n * NET_PAD_BYTES;
    put32(out + o, in->ack);
    put32(out + o + 4, in->window);
    put64(out + o + 8, in->hash);
    put32(out + o + 16, (uint32_t)in->slack_us);
    put16(out + o + 20, in->spread_100us);
    out[o + 22] = in->delay;
    out[o + 23] = in->pace_flags;
    return need;
}

int net_dec_input(const uint8_t *in, size_t len, struct net_input *out)
{
    size_t o = NET_HDR_BYTES;
    uint8_t n;

    if (len < o + 5)
        return -1;
    n = in[o + 4];
    if (n < 1 || n > NET_HISTORY || len != o + 5 + (size_t)n * NET_PAD_BYTES + 24)
        return -1;
    memset(out, 0, sizeof *out);
    out->first = get32(in + o);
    out->n = n;
    o += 5;
    memcpy(out->states, in + o, (size_t)n * NET_PAD_BYTES);
    o += (size_t)n * NET_PAD_BYTES;
    out->ack = get32(in + o);
    out->window = get32(in + o + 4);
    out->hash = get64(in + o + 8);
    out->slack_us = (int32_t)get32(in + o + 16);
    out->spread_100us = get16(in + o + 20);
    out->delay = in[o + 22];
    out->pace_flags = in[o + 23];
    /* The connected byte is a flag; anything else is not ours. */
    for (int i = 0; i < n; i++)
        if (out->states[i][NET_PAD_BYTES - 1] > 1)
            return -1;
    return 0;
}

/* id 1, total 4, chunk 4, len 2, data */
size_t net_enc_blob(uint8_t *out, size_t cap, const struct net_hdr *h,
                    const struct net_blob *b)
{
    size_t need = NET_HDR_BYTES + 11 + b->len;

    if (b->len > NET_BLOB_CHUNK || b->total > NET_BLOB_MAX || cap < need
            || !net_put_hdr(out, cap, h))
        return 0;
    out[NET_HDR_BYTES] = b->id;
    put32(out + NET_HDR_BYTES + 1, b->total);
    put32(out + NET_HDR_BYTES + 5, b->chunk);
    put16(out + NET_HDR_BYTES + 9, b->len);
    if (b->len)
        memcpy(out + NET_HDR_BYTES + 11, b->data, b->len);
    return need;
}

int net_dec_blob(const uint8_t *in, size_t len, struct net_blob *out)
{
    const uint8_t *p = in + NET_HDR_BYTES;
    uint32_t chunks;

    if (len < NET_HDR_BYTES + 11)
        return -1;
    out->id = p[0];
    out->total = get32(p + 1);
    out->chunk = get32(p + 5);
    out->len = get16(p + 9);
    out->data = p + 11;
    if (out->id < NET_BLOB_INFO || out->id > NET_BLOB_PAGES || out->total > NET_BLOB_MAX
            || out->len > NET_BLOB_CHUNK || len != NET_HDR_BYTES + 11 + (size_t)out->len)
        return -1;
    /* Every chunk but the last is full, and the last holds the rest. */
    chunks = (out->total + NET_BLOB_CHUNK - 1) / NET_BLOB_CHUNK;
    if (out->total == 0 ? out->chunk != 0 || out->len != 0
                        : out->chunk >= chunks
                          || out->len != (out->chunk + 1 < chunks
                                          ? NET_BLOB_CHUNK
                                          : out->total - out->chunk * NET_BLOB_CHUNK))
        return -1;
    return 0;
}

size_t net_enc_small(uint8_t *out, size_t cap, const struct net_hdr *h,
                     const struct net_small *s)
{
    if (cap < NET_HDR_BYTES + 12 || !net_put_hdr(out, cap, h))
        return 0;
    put64(out + NET_HDR_BYTES, s->a);
    put32(out + NET_HDR_BYTES + 8, s->b);
    return NET_HDR_BYTES + 12;
}

int net_dec_small(const uint8_t *in, size_t len, struct net_small *out)
{
    if (len != NET_HDR_BYTES + 12)
        return -1;
    out->a = get64(in + NET_HDR_BYTES);
    out->b = get32(in + NET_HDR_BYTES + 8);
    return 0;
}

size_t net_enc_reason(uint8_t *out, size_t cap, const struct net_hdr *h, const char *why)
{
    size_t n = why ? strlen(why) : 0;

    if (n > NET_REASON_MAX)
        n = NET_REASON_MAX;
    if (cap < NET_HDR_BYTES + 1 + n || !net_put_hdr(out, cap, h))
        return 0;
    out[NET_HDR_BYTES] = (uint8_t)n;
    memcpy(out + NET_HDR_BYTES + 1, why, n);
    return NET_HDR_BYTES + 1 + n;
}

int net_dec_reason(const uint8_t *in, size_t len, char *out, size_t n)
{
    size_t k;

    if (len < NET_HDR_BYTES + 1 || len != NET_HDR_BYTES + 1 + (size_t)in[NET_HDR_BYTES] || !n)
        return -1;
    k = in[NET_HDR_BYTES];
    if (k > n - 1)
        k = n - 1;
    memcpy(out, in + NET_HDR_BYTES + 1, k);
    out[k] = 0;
    /* A reason is shown to the player: no control bytes. */
    for (size_t i = 0; i < k; i++)
        if ((unsigned char)out[i] < 0x20)
            out[i] = ' ';
    return 0;
}

uint64_t net_fnv64(const void *p, size_t n, uint64_t h)
{
    const uint8_t *b = (const uint8_t *)p;

    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001B3ull;
    }
    return h;
}
