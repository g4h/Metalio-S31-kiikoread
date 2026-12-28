/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：独立 DRM-free MOBI / AZW3 (KF8) 解析器。支持 PalmDOC / HUFF/CDIC 解压、章节索引、NCX 目录、插图及封面提取。
 * English: Independent DRM-free MOBI / AZW3 (KF8) parser supporting PalmDOC / HUFF/CDIC, chapters, NCX TOC, images and cover.
 */
#include "book_mobi.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

static inline void mobi_yield_periodic(uint32_t iter) {
#ifdef ESP_PLATFORM
    if ((iter & 15u) == 15u) vTaskDelay(1);
#else
    (void)iter;
#endif
}

#include "book_cover.h"

#define MOBI_MAX_RECORDS      32768u
#define MOBI_MAX_TEXT_RECS    16384u
#define MOBI_MAX_CHAPTERS     4096u
#define MOBI_MAX_NAV          4096u
#define MOBI_MAX_CSS_BYTES    (64u * 1024u)
#define MOBI_MAX_REC_BYTES    (4u * 1024u * 1024u)
#define MOBI_CHUNK_TARGET     (48u * 1024u)
#define MOBI_CHUNK_HARD_MAX   (64u * 1024u)
#define MOBI_TITLE_CAP        160u
#define MOBI_AUTHOR_CAP       128u
#define MOBI_HUFF_MAX_DEPTH   32u

static void *mobi_psram(size_t bytes) {
    if (!bytes) bytes = 1;
#ifdef ESP_PLATFORM
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(bytes);
#else
    return malloc(bytes);
#endif
}

static void *mobi_psram_calloc(size_t count, size_t elem) {
    size_t total = count * elem;
    void *p = mobi_psram(total ? total : 1);
    if (p && total) memset(p, 0, total);
    return p;
}

static uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

typedef struct {
    char *title;
    uint32_t start_off;
    uint32_t end_off;
    uint32_t skel_pos;
    uint32_t skel_len;
    uint32_t frag_first;
    uint32_t frag_count;
} mobi_chapter_t;

typedef struct {
    uint32_t insert_off;
    uint32_t pos;
    uint32_t len;
} mobi_frag_t;

typedef struct {
    char *title;
    size_t chapter;
    size_t source_offset;
} mobi_nav_t;

typedef struct {
    uint32_t rec_idx;
    const uint8_t *data;
    size_t len;
    uint32_t num_phrases;
    uint32_t bits;
} mobi_cdic_t;

typedef struct {
    bool valid;
    uint32_t dict1[256];
    uint32_t mincode[33];
    uint64_t maxcode[33];
    mobi_cdic_t *cdics;
    uint32_t cdic_count;
} mobi_huff_t;

struct book_mobi {
    FILE *fp;
    char source_path[512];
#if KIIKO_BOARD_METALIO47
    bool io_suspended;
    struct stat io_stat;
#endif
    uint32_t file_size;
    uint32_t num_records;
    uint32_t *rec_offsets;

    uint32_t hdr_rec;
    uint16_t compression;
    uint16_t text_rec_count;
    uint16_t text_rec_size;
    uint16_t extra_flags;
    uint32_t encoding;
    uint32_t file_version;
    uint32_t first_image_idx;
    uint32_t cover_rel;
    bool has_cover;
    uint32_t indx_rec_idx;
    uint32_t fdst_rec_idx;
    uint32_t fdst_count;
    uint32_t skel_rec_idx;
    uint32_t frag_rec_idx;
    uint32_t huff_rec_idx;
    uint32_t huff_rec_count;
    bool is_kf8;
    bool uses_skel_frag;

    mobi_huff_t huff;

    uint32_t *rec_uncomp_off; // size text_rec_count + 1
    uint32_t flow0_start;
    uint32_t flow0_end;
    uint32_t total_text_bytes;

    char *css;
    size_t css_len;

    mobi_chapter_t *chapters;
    size_t chapter_count;
    size_t chapter_cap;

    mobi_frag_t *frags;
    size_t frag_count;

    mobi_nav_t *navs;
    size_t nav_count;
    size_t nav_cap;

    char title[MOBI_TITLE_CAP];
    char author[MOBI_AUTHOR_CAP];
};

static esp_err_t read_record_span(FILE *fp, const uint32_t *offsets, uint32_t num_records,
                                  uint32_t file_size, uint32_t idx,
                                  uint8_t **out_buf, size_t *out_len, size_t max_bytes) {
    if (!fp || !offsets || idx >= num_records || !out_buf || !out_len) return ESP_ERR_INVALID_ARG;
    *out_buf = NULL;
    *out_len = 0;
    uint32_t start = offsets[idx];
    uint32_t end = (idx + 1u < num_records) ? offsets[idx + 1u] : file_size;
    if (start > file_size || end < start || end > file_size) return ESP_ERR_INVALID_SIZE;
    size_t len = (size_t)(end - start);
    if (max_bytes && len > max_bytes) len = max_bytes;
    if (len > MOBI_MAX_REC_BYTES) return ESP_ERR_INVALID_SIZE;
    uint8_t *buf = mobi_psram(len ? len : 1u);
    if (!buf) return ESP_ERR_NO_MEM;
    if (len > 0) {
        if (fseek(fp, (long)start, SEEK_SET) != 0 || fread(buf, 1, len, fp) != len) {
            free(buf);
            return ESP_FAIL;
        }
    }
    *out_buf = buf;
    *out_len = len;
    return ESP_OK;
}

static size_t cp1252_to_utf8(const uint8_t *src, size_t src_len, char *dst, size_t dst_cap) {
    static const uint16_t k_cp1252_80_9f[32] = {
        0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
        0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
    };
    if (!dst || !dst_cap) return 0;
    size_t o = 0;
    for (size_t i = 0; i < src_len && o + 4 < dst_cap; ++i) {
        uint8_t c = src[i];
        if (c < 0x80u) {
            if (c) dst[o++] = (char)c;
        } else {
            uint32_t cp = (c < 0xA0u) ? (uint32_t)k_cp1252_80_9f[c - 0x80u] : (uint32_t)c;
            if (cp < 0x800u) {
                dst[o++] = (char)(0xC0u | (cp >> 6));
                dst[o++] = (char)(0x80u | (cp & 0x3Fu));
            } else {
                dst[o++] = (char)(0xE0u | (cp >> 12));
                dst[o++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                dst[o++] = (char)(0x80u | (cp & 0x3Fu));
            }
        }
    }
    dst[o] = 0;
    return o;
}

static void copy_decoded_text(char *dst, size_t cap, const uint8_t *src, size_t len, uint32_t encoding) {
    if (!dst || !cap) return;
    dst[0] = 0;
    while (len > 0 && src[len - 1] == 0) --len;
    if (!len) return;
    if (encoding == 1252u) {
        cp1252_to_utf8(src, len, dst, cap);
        return;
    }
    size_t n = len < cap - 1u ? len : cap - 1u;
    while (n > 0 && ((unsigned char)src[n] & 0xC0u) == 0x80u && n == cap - 1u) --n;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static size_t strip_trailing_bytes(const uint8_t *data, size_t len, uint16_t flags) {
    if (!data || !len) return 0;
    size_t end = len;
    for (int bit = 15; bit >= 1; --bit) {
        if (!(flags & (1u << bit))) continue;
        if (end == 0) return 0;
        uint32_t size = 0;
        unsigned shift = 0;
        size_t pos = end;
        for (unsigned k = 0; k < 4u && pos > 0; ++k) {
            uint8_t b = data[--pos];
            size |= ((uint32_t)(b & 0x7Fu)) << shift;
            shift += 7u;
            if (b & 0x80u) break;
        }
        if (size == 0 || size > end) return end;
        end -= size;
    }
    if ((flags & 0x0001u) && end > 0) {
        size_t mb = (size_t)(data[end - 1] & 0x03u) + 1u;
        if (mb > end) mb = end;
        end -= mb;
    }
    return end;
}

static bool buf_append(uint8_t **buf, size_t *len, size_t *cap, const uint8_t *src, size_t n) {
    if (!n) return true;
    if (*len + n > *cap) {
        size_t next = *cap ? *cap : 4096u;
        while (next < *len + n) {
            if (next > MOBI_MAX_REC_BYTES) return false;
            next *= 2u;
        }
        uint8_t *nb = mobi_psram(next);
        if (!nb) return false;
        if (*buf && *len) memcpy(nb, *buf, *len);
        free(*buf);
        *buf = nb;
        *cap = next;
    }
    memcpy(*buf + *len, src, n);
    *len += n;
    return true;
}

static esp_err_t decompress_palmdoc(const uint8_t *src, size_t src_len,
                                    uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    size_t cap = src_len * 2u + 256u;
    if (cap < 4096u) cap = 4096u;
    uint8_t *dst = mobi_psram(cap);
    if (!dst) return ESP_ERR_NO_MEM;
    size_t len = 0;
    size_t i = 0;
    while (i < src_len) {
        uint8_t c = src[i++];
        if (c == 0x00u || (c >= 0x09u && c <= 0x7Fu)) {
            if (!buf_append(&dst, &len, &cap, &c, 1)) { free(dst); return ESP_ERR_NO_MEM; }
        } else if (c >= 0x01u && c <= 0x08u) {
            size_t cnt = c;
            if (i + cnt > src_len) cnt = src_len - i;
            if (!buf_append(&dst, &len, &cap, src + i, cnt)) { free(dst); return ESP_ERR_NO_MEM; }
            i += cnt;
        } else if (c >= 0x80u && c <= 0xBFu) {
            if (i >= src_len) break;
            uint8_t c2 = src[i++];
            uint16_t pair = (uint16_t)(((uint16_t)c << 8) | c2);
            size_t dist = (pair >> 3) & 0x07FFu;
            size_t rlen = (pair & 0x07u) + 3u;
            if (dist == 0 || dist > len) {
                free(dst);
                return ESP_ERR_INVALID_RESPONSE;
            }
            if (len + rlen > cap) {
                static const uint8_t zeros[16] = {0};
                size_t old_len = len;
                if (rlen > sizeof(zeros) || !buf_append(&dst, &len, &cap, zeros, rlen)) {
                    free(dst);
                    return ESP_ERR_NO_MEM;
                }
                len = old_len;
            }
            for (size_t k = 0; k < rlen; ++k) {
                dst[len] = dst[len - dist];
                ++len;
            }
        } else {
            uint8_t pair[2] = {' ', (uint8_t)(c ^ 0x80u)};
            if (!buf_append(&dst, &len, &cap, pair, 2)) { free(dst); return ESP_ERR_NO_MEM; }
        }
    }
    *out_buf = dst;
    *out_len = len;
    return ESP_OK;
}

static void huff_free(mobi_huff_t *h) {
    if (!h) return;
    if (h->cdics) {
        for (uint32_t i = 0; i < h->cdic_count; ++i) free((void *)h->cdics[i].data);
        free(h->cdics);
    }
    memset(h, 0, sizeof(*h));
}

static esp_err_t huff_init(book_mobi_t *book) {
    if (!book->huff_rec_count || book->huff_rec_idx >= book->num_records) return ESP_ERR_INVALID_ARG;
    uint8_t *hdat = NULL;
    size_t hlen = 0;
    esp_err_t err = read_record_span(book->fp, book->rec_offsets, book->num_records,
                                     book->file_size, book->huff_rec_idx, &hdat, &hlen, 0);
    if (err != ESP_OK) return err;
    if (hlen < 24u || memcmp(hdat, "HUFF", 4) != 0) {
        free(hdat);
        return ESP_ERR_INVALID_RESPONSE;
    }
    uint32_t off1 = be32(hdat + 8);
    uint32_t off2 = be32(hdat + 12);
    if ((size_t)off1 + 256u * 4u > hlen || (size_t)off2 + 64u * 4u > hlen) {
        free(hdat);
        return ESP_ERR_INVALID_SIZE;
    }
    for (int i = 0; i < 256; ++i) {
        book->huff.dict1[i] = be32(hdat + off1 + i * 4);
    }
    book->huff.mincode[0] = 0;
    book->huff.maxcode[0] = 0;
    for (int cl = 1; cl <= 32; ++cl) {
        uint32_t mn = be32(hdat + off2 + (cl - 1) * 8);
        uint32_t mx = be32(hdat + off2 + (cl - 1) * 8 + 4);
        unsigned shift = (unsigned)(32 - cl);
        book->huff.mincode[cl] = (shift < 32u) ? (mn << shift) : 0u;
        book->huff.maxcode[cl] = (((uint64_t)mx + 1ULL) << shift) - 1ULL;
    }
    free(hdat);

    uint32_t cdic_n = book->huff_rec_count > 1u ? book->huff_rec_count - 1u : 0u;
    if (!cdic_n || book->huff_rec_idx + cdic_n >= book->num_records) return ESP_ERR_INVALID_ARG;
    book->huff.cdics = mobi_psram_calloc(cdic_n, sizeof(mobi_cdic_t));
    if (!book->huff.cdics) return ESP_ERR_NO_MEM;
    book->huff.cdic_count = cdic_n;
    for (uint32_t i = 0; i < cdic_n; ++i) {
        uint8_t *cdat = NULL;
        size_t clen = 0;
        err = read_record_span(book->fp, book->rec_offsets, book->num_records,
                               book->file_size, book->huff_rec_idx + 1u + i, &cdat, &clen, 0);
        if (err != ESP_OK) { huff_free(&book->huff); return err; }
        if (clen < 16u || memcmp(cdat, "CDIC", 4) != 0) {
            free(cdat);
            huff_free(&book->huff);
            return ESP_ERR_INVALID_RESPONSE;
        }
        book->huff.cdics[i].rec_idx = book->huff_rec_idx + 1u + i;
        book->huff.cdics[i].data = cdat;
        book->huff.cdics[i].len = clen;
        book->huff.cdics[i].num_phrases = be32(cdat + 8);
        book->huff.cdics[i].bits = be32(cdat + 12);
    }
    book->huff.valid = true;
    return ESP_OK;
}

static esp_err_t decompress_huff(const mobi_huff_t *h, const uint8_t *src, size_t src_len,
                                 uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (!h->valid) return ESP_ERR_INVALID_STATE;
    size_t cap = src_len * 3u + 256u;
    if (cap < 4096u) cap = 4096u;
    uint8_t *dst = mobi_psram(cap);
    if (!dst) return ESP_ERR_NO_MEM;
    size_t len = 0;
    /* Re-run using clean MSB bitreader for 100% precision across 32-bit boundaries */
    uint64_t bitbuf = 0;
    int bitcnt = 0;
    size_t pos = 0;
    int total_bits = (int)(src_len * 8u);
    /* Inline root decoder with clean 64-bit accumulator */
    typedef struct {
        const uint8_t *src;
        size_t src_len;
        size_t pos;
        uint64_t buf;
        int cnt;
        int rem;
    } bit_state_t;
    (void)bitbuf; (void)bitcnt; (void)pos; (void)total_bits;

    /* Clean recursive closure via helper struct */
    struct local_ctx {
        const mobi_huff_t *h;
        uint8_t **dst;
        size_t *len;
        size_t *cap;
    } ctx = {h, &dst, &len, &cap};

    /* Replace call below with clean bit-exact recursive decoder */
    esp_err_t err = ESP_OK;
    bit_state_t *stk = mobi_psram_calloc(MOBI_HUFF_MAX_DEPTH + 1u, sizeof(bit_state_t));
    if (!stk) {
        free(dst);
        return ESP_ERR_NO_MEM;
    }
    unsigned sp = 0;
    stk[0] = (bit_state_t){src, src_len, 0, 0, 0, (int)(src_len * 8u)};

    while (true) {
        bit_state_t *b = &stk[sp];
        if (b->rem <= 0) {
            if (sp == 0) break;
            --sp;
            continue;
        }
        while (b->cnt < 32 && b->pos < b->src_len) {
            b->buf = (b->buf << 8) | b->src[b->pos++];
            b->cnt += 8;
        }
        uint32_t x = (b->cnt >= 32)
            ? (uint32_t)(b->buf >> (b->cnt - 32))
            : (uint32_t)(b->buf << (32 - b->cnt));
        uint32_t v = ctx.h->dict1[x >> 24];
        int codelen = (int)(v & 0x1Fu);
        bool term = (v & 0x80u) != 0u;
        uint64_t maxcode;
        if (term) {
            maxcode = (((uint64_t)(v >> 8) + 1ULL) << (32 - codelen)) - 1ULL;
        } else {
            if (codelen < 1) codelen = 1;
            while (codelen < 32 && x < ctx.h->mincode[codelen]) ++codelen;
            maxcode = ctx.h->maxcode[codelen];
        }
        if (codelen <= 0 || codelen > b->rem) {
            b->rem = 0;
            continue;
        }
        uint32_t r = (uint32_t)((maxcode - (uint64_t)x) >> (32 - codelen));
        b->cnt -= codelen;
        b->rem -= codelen;
        if (b->cnt < 64) {
            b->buf &= (b->cnt > 0) ? ((1ULL << b->cnt) - 1ULL) : 0ULL;
        }

        if (ctx.h->cdic_count == 0) { err = ESP_ERR_INVALID_STATE; break; }
        uint32_t bits = ctx.h->cdics[0].bits;
        if (bits > 20u) { err = ESP_ERR_INVALID_STATE; break; }
        uint32_t cdic_i = r >> bits;
        uint32_t sub = r & ((1u << bits) - 1u);
        if (cdic_i >= ctx.h->cdic_count) { err = ESP_ERR_INVALID_RESPONSE; break; }
        const mobi_cdic_t *c = &ctx.h->cdics[cdic_i];
        if (16u + (size_t)sub * 2u + 2u > c->len) { err = ESP_ERR_INVALID_SIZE; break; }
        uint32_t phrase_off = 16u + (uint32_t)be16(c->data + 16u + sub * 2u);
        if (phrase_off + 2u > c->len) { err = ESP_ERR_INVALID_SIZE; break; }
        uint16_t flag_len = be16(c->data + phrase_off);
        size_t blen = (size_t)(flag_len & 0x7FFFu);
        bool is_leaf = (flag_len & 0x8000u) != 0u;
        if (phrase_off + 2u + blen > c->len) { err = ESP_ERR_INVALID_SIZE; break; }
        const uint8_t *pdata = c->data + phrase_off + 2u;
        if (is_leaf) {
            if (!buf_append(ctx.dst, ctx.len, ctx.cap, pdata, blen)) { err = ESP_ERR_NO_MEM; break; }
        } else {
            if (sp >= MOBI_HUFF_MAX_DEPTH) { err = ESP_ERR_INVALID_STATE; break; }
            ++sp;
            stk[sp] = (bit_state_t){pdata, blen, 0, 0, 0, (int)(blen * 8u)};
        }
    }
    free(stk);
    if (err != ESP_OK) {
        free(dst);
        return err;
    }
    *out_buf = dst;
    *out_len = len;
    return ESP_OK;
}

static esp_err_t decompress_text_record(const book_mobi_t *book, uint16_t text_idx,
                                        uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (text_idx >= book->text_rec_count) return ESP_ERR_INVALID_ARG;
    uint32_t rec_id = book->hdr_rec + 1u + text_idx;
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    esp_err_t err = read_record_span(book->fp, book->rec_offsets, book->num_records,
                                     book->file_size, rec_id, &raw, &raw_len, 0);
    if (err != ESP_OK) return err;
    size_t payload_len = strip_trailing_bytes(raw, raw_len, book->extra_flags);
    if (book->compression == 1u) {
        uint8_t *buf = mobi_psram(payload_len ? payload_len : 1u);
        if (!buf) { free(raw); return ESP_ERR_NO_MEM; }
        if (payload_len) memcpy(buf, raw, payload_len);
        free(raw);
        *out_buf = buf;
        *out_len = payload_len;
        return ESP_OK;
    }
    if (book->compression == 2u) {
        err = decompress_palmdoc(raw, payload_len, out_buf, out_len);
        free(raw);
        return err;
    }
    if (book->compression == 17480u) {
        err = decompress_huff(&book->huff, raw, payload_len, out_buf, out_len);
        free(raw);
        return err;
    }
    free(raw);
    return ESP_ERR_NOT_SUPPORTED;
}

typedef struct {
    char pdb_name[33];
    uint16_t compression;
    uint16_t text_rec_count;
    uint16_t text_rec_size;
    uint16_t encryption;
    uint16_t extra_flags;
    uint32_t encoding;
    uint32_t file_version;
    uint32_t hdr_rec;
    uint32_t first_image_idx;
    uint32_t cover_rel;
    bool has_cover;
    uint32_t indx_rec_idx;
    uint32_t fdst_rec_idx;
    uint32_t fdst_count;
    uint32_t skel_rec_idx;
    uint32_t frag_rec_idx;
    uint32_t huff_rec_idx;
    uint32_t huff_rec_count;
    uint32_t kf8_boundary;
    char title[MOBI_TITLE_CAP];
    char author[MOBI_AUTHOR_CAP];
} mobi_parsed_hdr_t;

static esp_err_t parse_mobi_header_record(FILE *fp, const uint32_t *offsets, uint32_t num_records,
                                          uint32_t file_size, uint32_t rec_idx,
                                          mobi_parsed_hdr_t *out) {
    uint8_t *hdr = NULL;
    size_t hlen = 0;
    esp_err_t err = read_record_span(fp, offsets, num_records, file_size, rec_idx, &hdr, &hlen, 65536u);
    if (err != ESP_OK) return err;
    if (hlen < 16u) { free(hdr); return ESP_ERR_INVALID_RESPONSE; }

    out->hdr_rec = rec_idx;
    out->compression = be16(hdr + 0);
    out->text_rec_count = be16(hdr + 8);
    out->text_rec_size = be16(hdr + 10);
    out->encryption = be16(hdr + 12);
    out->encoding = 65001u;
    out->first_image_idx = UINT32_MAX;
    out->indx_rec_idx = UINT32_MAX;
    out->fdst_rec_idx = UINT32_MAX;
    out->skel_rec_idx = UINT32_MAX;
    out->frag_rec_idx = UINT32_MAX;
    out->huff_rec_idx = UINT32_MAX;
    out->kf8_boundary = UINT32_MAX;

    if (out->encryption != 0u) {
        free(hdr);
        return ESP_ERR_NOT_SUPPORTED;
    }

    if (hlen >= 132u && memcmp(hdr + 16, "MOBI", 4) == 0) {
        uint32_t mobi_len = be32(hdr + 20);
        out->encoding = be32(hdr + 28);
        out->file_version = be32(hdr + 36);
        uint32_t fn_off = be32(hdr + 84);
        uint32_t fn_len = be32(hdr + 88);
        out->first_image_idx = be32(hdr + 108);
        out->huff_rec_idx = be32(hdr + 112);
        out->huff_rec_count = be32(hdr + 116);
        uint32_t exth_flags = be32(hdr + 128);
        if (mobi_len >= 228u && hlen >= 244u) {
            out->extra_flags = be16(hdr + 242);
        }
        if (mobi_len >= 232u && hlen >= 248u) {
            out->indx_rec_idx = be32(hdr + 244);
        }
        if (out->file_version >= 8u && hlen >= 256u) {
            out->fdst_rec_idx = be32(hdr + 192);
            out->fdst_count = be32(hdr + 196);
            out->frag_rec_idx = be32(hdr + 248);
            out->skel_rec_idx = be32(hdr + 252);
        }
        if (!out->title[0] && fn_len > 0 && (size_t)fn_off + fn_len <= hlen) {
            copy_decoded_text(out->title, sizeof(out->title), hdr + fn_off, fn_len, out->encoding);
        }

        size_t exth_off = 16u + (size_t)mobi_len;
        if ((exth_flags & 0x40u) && exth_off + 12u <= hlen && memcmp(hdr + exth_off, "EXTH", 4) == 0) {
            uint32_t rec_cnt = be32(hdr + exth_off + 8);
            size_t pos = exth_off + 12u;
            char exth_title[MOBI_TITLE_CAP] = {0};
            for (uint32_t i = 0; i < rec_cnt && pos + 8u <= hlen; ++i) {
                uint32_t tag = be32(hdr + pos);
                uint32_t rlen = be32(hdr + pos + 4);
                if (rlen < 8u || pos + rlen > hlen) break;
                const uint8_t *val = hdr + pos + 8u;
                size_t vlen = rlen - 8u;
                if (tag == 100u && vlen > 0 && !out->author[0]) {
                    copy_decoded_text(out->author, sizeof(out->author), val, vlen, out->encoding);
                } else if (tag == 503u && vlen > 0 && !exth_title[0]) {
                    copy_decoded_text(exth_title, sizeof(exth_title), val, vlen, out->encoding);
                } else if (tag == 201u && vlen >= 4u) {
                    uint32_t cv = be32(val);
                    if (cv != UINT32_MAX) { out->cover_rel = cv; out->has_cover = true; }
                } else if (tag == 202u && vlen >= 4u && !out->has_cover) {
                    uint32_t th = be32(val);
                    if (th != UINT32_MAX) { out->cover_rel = th; out->has_cover = true; }
                } else if (tag == 121u && vlen >= 4u) {
                    out->kf8_boundary = be32(val);
                }
                pos += rlen;
            }
            if (exth_title[0]) snprintf(out->title, sizeof(out->title), "%s", exth_title);
        }
    }
    if (!out->title[0] && out->pdb_name[0]) {
        snprintf(out->title, sizeof(out->title), "%s", out->pdb_name);
    }
    free(hdr);
    return ESP_OK;
}

static esp_err_t parse_pdb_and_headers(FILE *fp, const char *path,
                                       uint32_t **out_offsets, uint32_t *out_num_rec,
                                       uint32_t *out_file_size, mobi_parsed_hdr_t *out_hdr) {
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || st.st_size < 78 || (uint64_t)st.st_size > UINT32_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint32_t file_size = (uint32_t)st.st_size;
    uint8_t pdb[78];
    if (fseek(fp, 0, SEEK_SET) != 0 || fread(pdb, 1, sizeof(pdb), fp) != sizeof(pdb)) {
        return ESP_FAIL;
    }
    if (!((memcmp(pdb + 60, "BOOKMOBI", 8) == 0) || (memcmp(pdb + 60, "TEXtREAd", 8) == 0))) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint16_t num_rec = be16(pdb + 76);
    if (num_rec < 2u || num_rec > MOBI_MAX_RECORDS || 78u + (uint32_t)num_rec * 8u > file_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint32_t *offsets = mobi_psram((size_t)num_rec * sizeof(uint32_t));
    if (!offsets) return ESP_ERR_NO_MEM;
    uint8_t *tbl = mobi_psram((size_t)num_rec * 8u);
    if (!tbl) { free(offsets); return ESP_ERR_NO_MEM; }
    if (fread(tbl, 1, (size_t)num_rec * 8u, fp) != (size_t)num_rec * 8u) {
        free(tbl); free(offsets); return ESP_FAIL;
    }
    for (uint16_t i = 0; i < num_rec; ++i) {
        offsets[i] = be32(tbl + (size_t)i * 8u);
        if (offsets[i] > file_size || (i > 0 && offsets[i] < offsets[i - 1u])) {
            free(tbl); free(offsets); return ESP_ERR_INVALID_SIZE;
        }
    }
    free(tbl);

    memset(out_hdr, 0, sizeof(*out_hdr));
    copy_decoded_text(out_hdr->pdb_name, sizeof(out_hdr->pdb_name), pdb, 32u, 65001u);

    esp_err_t err = parse_mobi_header_record(fp, offsets, num_rec, file_size, 0, out_hdr);
    if (err != ESP_OK) { free(offsets); return err; }

    /* Dual-format combo file: jump to KF8 boundary when opening .azw3 or when MOBI6 text is empty */
    const char *ext = path ? strrchr(path, '.') : NULL;
    bool prefer_kf8 = ext && (!strcasecmp(ext, ".azw3"));
    if (out_hdr->file_version < 8u && out_hdr->kf8_boundary != UINT32_MAX &&
        out_hdr->kf8_boundary > 0u && out_hdr->kf8_boundary < num_rec &&
        (prefer_kf8 || out_hdr->text_rec_count == 0u)) {
        mobi_parsed_hdr_t kf8 = {0};
        memcpy(kf8.pdb_name, out_hdr->pdb_name, sizeof(kf8.pdb_name));
        if (parse_mobi_header_record(fp, offsets, num_rec, file_size, out_hdr->kf8_boundary, &kf8) == ESP_OK &&
            kf8.file_version >= 8u && kf8.text_rec_count > 0u) {
            if (kf8.first_image_idx == UINT32_MAX) kf8.first_image_idx = out_hdr->first_image_idx;
            if (!kf8.has_cover && out_hdr->has_cover) { kf8.has_cover = true; kf8.cover_rel = out_hdr->cover_rel; }
            if (!kf8.author[0] && out_hdr->author[0]) snprintf(kf8.author, sizeof(kf8.author), "%s", out_hdr->author);
            if (!kf8.title[0] && out_hdr->title[0]) snprintf(kf8.title, sizeof(kf8.title), "%s", out_hdr->title);
            *out_hdr = kf8;
        }
    }

    *out_offsets = offsets;
    *out_num_rec = num_rec;
    *out_file_size = file_size;
    return ESP_OK;
}

static bool probe_image_magic(const uint8_t *data, size_t len, bool *is_png) {
    if (!data || len < 4u) return false;
    if (len >= 8u && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) {
        if (is_png) *is_png = true;
        return true;
    }
    if (data[0] == 0xFFu && data[1] == 0xD8u) {
        if (is_png) *is_png = false;
        return true;
    }
    return false;
}

static int32_t resolve_mobi_image_record(const book_mobi_t *book, const char *src) {
    if (!book || !src || !*src || book->first_image_idx == UINT32_MAX) return -1;
    uint32_t one_based = 0;
    if (!strncasecmp(src, "kindle:embed:", 13)) {
        const char *p = src + 13;
        for (int i = 0; i < 4 && p[i] && p[i] != '?'; ++i) {
            char c = (char)toupper((unsigned char)p[i]);
            unsigned d;
            if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
            else if (c >= 'A' && c <= 'V') d = (unsigned)(c - 'A' + 10);
            else return -1;
            one_based = (one_based << 5) | d;
        }
    } else {
        const char *p = src;
        if (!isdigit((unsigned char)*p)) return -1;
        while (*p) {
            if (!isdigit((unsigned char)*p)) break;
            one_based = one_based * 10u + (uint32_t)(*p - '0');
            ++p;
        }
    }
    if (one_based == 0u) return -1;
    uint32_t rec = book->first_image_idx + (one_based - 1u);
    if (rec >= book->num_records) return -1;
    return (int32_t)rec;
}

static uint32_t resolve_combo_rec(const book_mobi_t *book, uint32_t rel_or_abs, const char magic4[4]) {
    if (rel_or_abs == UINT32_MAX) return UINT32_MAX;
    uint32_t candidates[2] = {
        book->hdr_rec ? (book->hdr_rec + rel_or_abs) : rel_or_abs,
        rel_or_abs
    };
    for (int i = 0; i < (book->hdr_rec ? 2 : 1); ++i) {
        uint32_t r = candidates[i];
        if (r >= book->num_records) continue;
        uint8_t head[4];
        uint32_t start = book->rec_offsets[r];
        uint32_t end = (r + 1u < book->num_records) ? book->rec_offsets[r + 1u] : book->file_size;
        if (end >= start + 4u && fseek(book->fp, (long)start, SEEK_SET) == 0 &&
            fread(head, 1, 4, book->fp) == 4 && memcmp(head, magic4, 4) == 0) {
            return r;
        }
    }
    return UINT32_MAX;
}

/* Stream text range [start_off, end_off) using preindexed rec_uncomp_off[] */
static esp_err_t read_text_range(const book_mobi_t *book, uint32_t start_off, uint32_t end_off,
                                 char **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (end_off <= start_off || end_off > book->total_text_bytes) return ESP_ERR_INVALID_ARG;
    size_t want = (size_t)(end_off - start_off);
    if (want > HTML_TEXT_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    char *raw = mobi_psram(want + 1u);
    if (!raw) return ESP_ERR_NO_MEM;
    size_t filled = 0;

    for (uint16_t r = 0; r < book->text_rec_count; ++r) {
        uint32_t r0 = book->rec_uncomp_off[r];
        uint32_t r1 = book->rec_uncomp_off[r + 1u];
        if (r1 <= start_off) continue;
        if (r0 >= end_off) break;
        mobi_yield_periodic(r);
        uint8_t *rec_data = NULL;
        size_t rec_len = 0;
        esp_err_t err = decompress_text_record(book, r, &rec_data, &rec_len);
        if (err != ESP_OK) { free(raw); return err; }
        uint32_t s = start_off > r0 ? start_off - r0 : 0u;
        uint32_t e = end_off < r1 ? end_off - r0 : (uint32_t)rec_len;
        if (e > rec_len) e = (uint32_t)rec_len;
        if (e > s && filled + (size_t)(e - s) <= want) {
            memcpy(raw + filled, rec_data + s, (size_t)(e - s));
            filled += (size_t)(e - s);
        }
        free(rec_data);
    }
    raw[filled] = 0;
    if (book->encoding == 1252u) {
        size_t utf_cap = filled * 3u + 1u;
        char *utf = mobi_psram(utf_cap);
        if (!utf) { free(raw); return ESP_ERR_NO_MEM; }
        size_t ulen = cp1252_to_utf8((const uint8_t *)raw, filled, utf, utf_cap);
        free(raw);
        *out_buf = utf;
        *out_len = ulen;
        return ESP_OK;
    }
    *out_buf = raw;
    *out_len = filled;
    return ESP_OK;
}

static bool add_chapter(book_mobi_t *book, const char *title, uint32_t start_off, uint32_t end_off,
                        uint32_t skel_pos, uint32_t skel_len, uint32_t frag_first, uint32_t frag_count) {
    if (book->chapter_count >= MOBI_MAX_CHAPTERS) return false;
    if (book->chapter_count == book->chapter_cap) {
        size_t next = book->chapter_cap ? book->chapter_cap * 2u : 32u;
        if (next > MOBI_MAX_CHAPTERS) next = MOBI_MAX_CHAPTERS;
        mobi_chapter_t *arr = mobi_psram_calloc(next, sizeof(mobi_chapter_t));
        if (!arr) return false;
        if (book->chapters && book->chapter_count) {
            memcpy(arr, book->chapters, book->chapter_count * sizeof(mobi_chapter_t));
        }
        free(book->chapters);
        book->chapters = arr;
        book->chapter_cap = next;
    }
    mobi_chapter_t *c = &book->chapters[book->chapter_count++];
    c->start_off = start_off;
    c->end_off = end_off;
    c->skel_pos = skel_pos;
    c->skel_len = skel_len;
    c->frag_first = frag_first;
    c->frag_count = frag_count;
    if (title && *title) {
        size_t tlen = strlen(title);
        c->title = mobi_psram(tlen + 1u);
        if (c->title) memcpy(c->title, title, tlen + 1u);
    }
    return true;
}

static bool add_nav(book_mobi_t *book, const char *title, size_t chapter, size_t source_offset) {
    if (!title || !*title || book->nav_count >= MOBI_MAX_NAV) return false;
    if (book->nav_count == book->nav_cap) {
        size_t next = book->nav_cap ? book->nav_cap * 2u : 64u;
        if (next > MOBI_MAX_NAV) next = MOBI_MAX_NAV;
        mobi_nav_t *arr = mobi_psram_calloc(next, sizeof(mobi_nav_t));
        if (!arr) return false;
        if (book->navs && book->nav_count) memcpy(arr, book->navs, book->nav_count * sizeof(mobi_nav_t));
        free(book->navs);
        book->navs = arr;
        book->nav_cap = next;
    }
    size_t len = strlen(title);
    char *copy = mobi_psram(len + 1u);
    if (!copy) return false;
    memcpy(copy, title, len + 1u);
    book->navs[book->nav_count++] = (mobi_nav_t){copy, chapter, source_offset};
    return true;
}

/* Forward INDX VWI: bit 0x80 marks the FINAL byte */
static uint32_t indx_read_vwi(const uint8_t *p, size_t avail, size_t *consumed) {
    uint32_t val = 0;
    size_t i = 0;
    while (i < avail && i < 5u) {
        uint8_t b = p[i++];
        val = (val << 7) | (uint32_t)(b & 0x7Fu);
        if (b & 0x80u) break;
    }
    *consumed = i;
    return val;
}

typedef struct {
    uint8_t tag;
    uint8_t nvals;
    uint8_t mask;
    uint8_t eof;
} tagx_def_t;

typedef void (*indx_entry_cb_t)(const char *name, uint32_t tag_pos, uint32_t tag_len,
                                uint32_t tag_label, uint32_t tag_fid, uint32_t tag_fid_off,
                                uint32_t present_mask, void *ctx);

static void parse_indx_table(const book_mobi_t *book, uint32_t meta_abs_rec,
                             const uint8_t *cncx, size_t cncx_len,
                             indx_entry_cb_t cb, void *ctx) {
    uint8_t *meta = NULL;
    size_t mlen = 0;
    if (read_record_span(book->fp, book->rec_offsets, book->num_records,
                         book->file_size, meta_abs_rec, &meta, &mlen, 0) != ESP_OK) return;
    if (mlen < 64u || memcmp(meta, "INDX", 4) != 0) { free(meta); return; }

    uint32_t hdr_len = be32(meta + 4);
    uint32_t num_leaves = be32(meta + 24);
    tagx_def_t defs[32];
    size_t def_count = 0;
    uint32_t ctrl_bytes = 0;

    if ((size_t)hdr_len + 12u <= mlen && memcmp(meta + hdr_len, "TAGX", 4) == 0) {
        uint32_t tagx_len = be32(meta + hdr_len + 4);
        ctrl_bytes = be32(meta + hdr_len + 8);
        if (tagx_len >= 12u && (size_t)hdr_len + tagx_len <= mlen && ctrl_bytes <= 8u) {
            size_t p = (size_t)hdr_len + 12u;
            size_t end = (size_t)hdr_len + tagx_len;
            while (p + 4u <= end && def_count < 32u) {
                defs[def_count++] = (tagx_def_t){meta[p], meta[p + 1], meta[p + 2], meta[p + 3]};
                p += 4u;
            }
        }
    }
    free(meta);
    if (!def_count || !ctrl_bytes || !num_leaves || meta_abs_rec + num_leaves >= book->num_records) return;

    for (uint32_t li = 0; li < num_leaves; ++li) {
        uint8_t *leaf = NULL;
        size_t llen = 0;
        if (read_record_span(book->fp, book->rec_offsets, book->num_records,
                             book->file_size, meta_abs_rec + 1u + li, &leaf, &llen, 0) != ESP_OK) break;
        if (llen < 32u || memcmp(leaf, "INDX", 4) != 0) { free(leaf); continue; }
        uint32_t idxt_off = be32(leaf + 20);
        uint32_t ecnt = be32(leaf + 24);
        if ((size_t)idxt_off + 4u + (size_t)ecnt * 2u > llen || memcmp(leaf + idxt_off, "IDXT", 4) != 0) {
            free(leaf);
            continue;
        }
        for (uint32_t ei = 0; ei < ecnt; ++ei) {
            uint16_t eoff = be16(leaf + idxt_off + 4u + (size_t)ei * 2u);
            if (eoff >= idxt_off) continue;
            uint8_t nlen = leaf[eoff];
            size_t p = (size_t)eoff + 1u;
            if (p + nlen + ctrl_bytes > idxt_off) continue;
            char name_buf[96];
            size_t copy_n = nlen < sizeof(name_buf) - 1u ? nlen : sizeof(name_buf) - 1u;
            memcpy(name_buf, leaf + p, copy_n);
            name_buf[copy_n] = 0;
            p += nlen;
            const uint8_t *ctrl = leaf + p;
            p += ctrl_bytes;

            uint32_t tag_pos = 0, tag_len = 0, tag_label = 0, tag_fid = 0, tag_fid_off = 0, pmask = 0;
            unsigned cb_idx = 0;
            for (size_t di = 0; di < def_count && cb_idx < ctrl_bytes; ++di) {
                if (defs[di].eof & 0x01u) { ++cb_idx; continue; }
                uint8_t cval = (uint8_t)(ctrl[cb_idx] & defs[di].mask);
                if (!cval) continue;
                uint32_t vcount = 0;
                if (cval == defs[di].mask) {
                    /* count bit values or VWI count */
                    uint8_t m = defs[di].mask;
                    unsigned bits_set = 0;
                    for (int b = 0; b < 8; ++b) if (m & (1u << b)) ++bits_set;
                    if (bits_set > 1u) {
                        size_t cons = 0;
                        uint32_t bytes_len = indx_read_vwi(leaf + p, idxt_off - p, &cons);
                        p += cons;
                        size_t vend = p + bytes_len <= idxt_off ? p + bytes_len : idxt_off;
                        uint32_t vi = 0;
                        while (p < vend) {
                            size_t c2 = 0;
                            uint32_t val = indx_read_vwi(leaf + p, vend - p, &c2);
                            p += c2;
                            if (defs[di].tag == 1u && vi == 0) { tag_pos = val; pmask |= (1u << 1); }
                            else if (defs[di].tag == 2u && vi == 0) { tag_len = val; pmask |= (1u << 2); }
                            else if (defs[di].tag == 3u && vi == 0) { tag_label = val; pmask |= (1u << 3); }
                            else if (defs[di].tag == 6u && vi == 0) { tag_fid = val; pmask |= (1u << 6); }
                            else if (defs[di].tag == 6u && vi == 1) { tag_fid_off = val; }
                            ++vi;
                        }
                        continue;
                    }
                    vcount = defs[di].nvals;
                } else {
                    unsigned tz = 0;
                    uint8_t m = defs[di].mask;
                    while (m && (m & 1u) == 0u) { m >>= 1; ++tz; }
                    vcount = (uint32_t)(cval >> tz) * defs[di].nvals;
                }
                for (uint32_t vi = 0; vi < vcount && p < idxt_off; ++vi) {
                    size_t cons = 0;
                    uint32_t val = indx_read_vwi(leaf + p, idxt_off - p, &cons);
                    p += cons;
                    if (defs[di].tag == 1u && vi == 0) { tag_pos = val; pmask |= (1u << 1); }
                    else if (defs[di].tag == 2u && vi == 0) { tag_len = val; pmask |= (1u << 2); }
                    else if (defs[di].tag == 3u && vi == 0) { tag_label = val; pmask |= (1u << 3); }
                    else if (defs[di].tag == 6u && vi == 0) { tag_fid = val; pmask |= (1u << 6); }
                    else if (defs[di].tag == 6u && vi == 1) { tag_fid_off = val; }
                }
            }

            if (cncx && (pmask & (1u << 3)) && tag_label < cncx_len) {
                size_t lcons = 0;
                uint32_t slen = indx_read_vwi(cncx + tag_label, cncx_len - tag_label, &lcons);
                size_t soff = tag_label + lcons;
                if (soff + slen <= cncx_len && slen > 0) {
                    copy_decoded_text(name_buf, sizeof(name_buf), cncx + soff, slen, book->encoding);
                }
            }
            cb(name_buf, tag_pos, tag_len, tag_label, tag_fid, tag_fid_off, pmask, ctx);
        }
        free(leaf);
    }
}

static uint8_t *load_indx_cncx(const book_mobi_t *book, uint32_t meta_abs_rec, size_t *out_len) {
    *out_len = 0;
    uint8_t *meta = NULL;
    size_t mlen = 0;
    if (read_record_span(book->fp, book->rec_offsets, book->num_records,
                         book->file_size, meta_abs_rec, &meta, &mlen, 0) != ESP_OK) return NULL;
    if (mlen < 64u || memcmp(meta, "INDX", 4) != 0) { free(meta); return NULL; }
    uint32_t num_leaves = be32(meta + 24);
    uint32_t cncx_cnt = be32(meta + 52);
    free(meta);
    if (!cncx_cnt || cncx_cnt > 64u || meta_abs_rec + 1u + num_leaves + cncx_cnt > book->num_records) return NULL;

    uint8_t *buf = NULL;
    size_t len = 0, cap = 0;
    for (uint32_t i = 0; i < cncx_cnt; ++i) {
        uint8_t *r = NULL;
        size_t rlen = 0;
        if (read_record_span(book->fp, book->rec_offsets, book->num_records,
                             book->file_size, meta_abs_rec + 1u + num_leaves + i, &r, &rlen, 0) != ESP_OK) {
            free(buf);
            return NULL;
        }
        bool ok = buf_append(&buf, &len, &cap, r, rlen);
        free(r);
        if (!ok) { free(buf); return NULL; }
    }
    *out_len = len;
    return buf;
}

typedef struct {
    book_mobi_t *book;
    size_t frag_cap;
} kf8_tbl_ctx_t;

static void on_skel_entry(const char *name, uint32_t tag_pos, uint32_t tag_len,
                          uint32_t tag_label, uint32_t tag_fid, uint32_t tag_fid_off,
                          uint32_t pmask, void *vctx) {
    (void)name; (void)tag_len; (void)tag_label;
    kf8_tbl_ctx_t *ctx = vctx;
    if (!(pmask & (1u << 1)) || !(pmask & (1u << 6))) return;
    /* In KF8 SKEL INDX: tag 1 = frag_count, tag 6 = (skel_pos, skel_len) */
    uint32_t fcnt = tag_pos;
    uint32_t pos = tag_fid;
    uint32_t len = tag_fid_off;
    (void)add_chapter(ctx->book, NULL, 0, 0, pos, len, 0, fcnt);
}

static void on_frag_entry(const char *name, uint32_t tag_pos, uint32_t tag_len,
                          uint32_t tag_label, uint32_t tag_fid, uint32_t tag_fid_off,
                          uint32_t pmask, void *vctx) {
    (void)tag_pos; (void)tag_len; (void)tag_label;
    kf8_tbl_ctx_t *ctx = vctx;
    if (!(pmask & (1u << 6))) return;
    /* In KF8 FRAG INDX: name = insert_offset, tag 6 = (frag_pos, frag_len) */
    uint32_t ins = (uint32_t)strtoul(name, NULL, 10);
    if (ctx->book->frag_count == ctx->frag_cap) {
        size_t next = ctx->frag_cap ? ctx->frag_cap * 2u : 64u;
        mobi_frag_t *arr = mobi_psram_calloc(next, sizeof(mobi_frag_t));
        if (!arr) return;
        if (ctx->book->frags && ctx->book->frag_count) {
            memcpy(arr, ctx->book->frags, ctx->book->frag_count * sizeof(mobi_frag_t));
        }
        free(ctx->book->frags);
        ctx->book->frags = arr;
        ctx->frag_cap = next;
    }
    ctx->book->frags[ctx->book->frag_count++] = (mobi_frag_t){ins, tag_fid, tag_fid_off};
}

static size_t find_split_point(const uint8_t *buf, size_t len, size_t max_pos) {
    static const char *const k_breaks[] = {"<mbp:pagebreak", "<MBP:PAGEBREAK", "</html>", "</HTML>"};
    for (size_t i = 0; i < sizeof(k_breaks) / sizeof(k_breaks[0]); ++i) {
        const char *k = k_breaks[i];
        size_t klen = strlen(k);
        for (size_t p = 64u; p + klen <= max_pos && p + klen <= len; ++p) {
            if (memcmp(buf + p, k, klen) == 0) {
                /* advance past '>' */
                size_t q = p + klen;
                while (q < len && buf[q] != '>') ++q;
                return (q < len) ? (q + 1u) : (p + klen);
            }
        }
    }
    if (len <= MOBI_CHUNK_TARGET) return len;
    /* Fallback: split near MOBI_CHUNK_TARGET on clean HTML closing tag */
    size_t lo = MOBI_CHUNK_TARGET > 8192u ? MOBI_CHUNK_TARGET - 8192u : 0u;
    size_t hi = max_pos < len ? max_pos : len;
    for (size_t p = hi; p > lo + 4u; --p) {
        if (buf[p - 1u] == '>' &&
            ((p >= 4u && memcmp(buf + p - 4u, "</p>", 4) == 0) ||
             (p >= 6u && memcmp(buf + p - 6u, "</div>", 6) == 0))) {
            return p;
        }
    }
    return hi;
}

static esp_err_t index_flow_slices(book_mobi_t *book, uint32_t start_off, uint32_t end_off) {
    /* Stream through records covering [start_off, end_off) and split at <mbp:pagebreak / </html> / ~48KB */
    uint8_t *win = NULL;
    size_t wlen = 0, wcap = 0;
    uint32_t win_base = start_off;

    for (uint16_t r = 0; r < book->text_rec_count; ++r) {
        uint32_t r0 = book->rec_uncomp_off[r];
        uint32_t r1 = book->rec_uncomp_off[r + 1u];
        if (r1 <= start_off) continue;
        if (r0 >= end_off) break;
        mobi_yield_periodic(r);

        uint8_t *rec = NULL;
        size_t rlen = 0;
        esp_err_t err = decompress_text_record(book, r, &rec, &rlen);
        if (err != ESP_OK) { free(win); return err; }
        uint32_t s = start_off > r0 ? start_off - r0 : 0u;
        uint32_t e = end_off < r1 ? end_off - r0 : (uint32_t)rlen;
        if (e > rlen) e = (uint32_t)rlen;
        if (e > s && !buf_append(&win, &wlen, &wcap, rec + s, (size_t)(e - s))) {
            free(rec); free(win); return ESP_ERR_NO_MEM;
        }
        free(rec);

        while (wlen >= MOBI_CHUNK_TARGET) {
            size_t cut = find_split_point(win, wlen, MOBI_CHUNK_HARD_MAX);
            if (!cut || cut > wlen) cut = wlen;
            if (!add_chapter(book, NULL, win_base, win_base + (uint32_t)cut, 0, 0, 0, 0)) {
                free(win); return ESP_OK;
            }
            memmove(win, win + cut, wlen - cut);
            wlen -= cut;
            win_base += (uint32_t)cut;
        }
    }
    while (wlen > 0) {
        size_t cut = find_split_point(win, wlen, MOBI_CHUNK_HARD_MAX);
        if (!cut || cut > wlen) cut = wlen;
        if (!add_chapter(book, NULL, win_base, win_base + (uint32_t)cut, 0, 0, 0, 0)) break;
        memmove(win, win + cut, wlen - cut);
        wlen -= cut;
        win_base += (uint32_t)cut;
    }
    free(win);
    return ESP_OK;
}

typedef struct {
    book_mobi_t *book;
} ncx_ctx_t;

static void on_ncx_entry(const char *name, uint32_t tag_pos, uint32_t tag_len,
                         uint32_t tag_label, uint32_t tag_fid, uint32_t tag_fid_off,
                         uint32_t pmask, void *vctx) {
    (void)tag_len; (void)tag_label;
    ncx_ctx_t *ctx = vctx;
    book_mobi_t *book = ctx->book;
    if (!name || !*name) return;
    if (book->uses_skel_frag && (pmask & (1u << 6))) {
        /* Map tag_fid to chapter containing frag[tag_fid] */
        for (size_t ci = 0; ci < book->chapter_count; ++ci) {
            mobi_chapter_t *c = &book->chapters[ci];
            if (tag_fid >= c->frag_first && tag_fid < c->frag_first + c->frag_count) {
                if (!c->title) {
                    size_t nlen = strlen(name);
                    c->title = mobi_psram(nlen + 1u);
                    if (c->title) memcpy(c->title, name, nlen + 1u);
                }
                (void)add_nav(book, name, ci, (size_t)tag_fid_off);
                return;
            }
        }
    }
    if (pmask & (1u << 1)) {
        for (size_t ci = 0; ci < book->chapter_count; ++ci) {
            const mobi_chapter_t *c = &book->chapters[ci];
            if (!book->uses_skel_frag && tag_pos >= c->start_off && tag_pos < c->end_off) {
                if (!c->title) {
                    size_t nlen = strlen(name);
                    ((mobi_chapter_t *)c)->title = mobi_psram(nlen + 1u);
                    if (c->title) memcpy(c->title, name, nlen + 1u);
                }
                (void)add_nav(book, name, ci, (size_t)(tag_pos - c->start_off));
                return;
            }
        }
    }
}

static esp_err_t load_chapter_html_raw(const book_mobi_t *book, size_t index, char **out_html, size_t *out_len) {
    if (!book || index >= book->chapter_count || !out_html || !out_len) return ESP_ERR_INVALID_ARG;
    const mobi_chapter_t *c = &book->chapters[index];
    if (!book->uses_skel_frag) {
        return read_text_range(book, c->start_off, c->end_off, out_html, out_len);
    }
    char *skel = NULL;
    size_t slen = 0;
    esp_err_t err = read_text_range(book, book->flow0_start + c->skel_pos,
                                    book->flow0_start + c->skel_pos + c->skel_len, &skel, &slen);
    if (err != ESP_OK) return err;
    if (!c->frag_count || c->frag_first + c->frag_count > book->frag_count) {
        *out_html = skel;
        *out_len = slen;
        return ESP_OK;
    }

    uint8_t *assembled = NULL;
    size_t alen = 0, acap = 0;
    size_t skel_cursor = 0;
    for (uint32_t fi = 0; fi < c->frag_count; ++fi) {
        const mobi_frag_t *f = &book->frags[c->frag_first + fi];
        size_t rel_ins = (f->insert_off >= c->skel_pos) ? (size_t)(f->insert_off - c->skel_pos) : skel_cursor;
        if (rel_ins > slen) rel_ins = slen;
        if (rel_ins > skel_cursor) {
            if (!buf_append(&assembled, &alen, &acap, (const uint8_t *)skel + skel_cursor, rel_ins - skel_cursor)) {
                free(skel); free(assembled); return ESP_ERR_NO_MEM;
            }
            skel_cursor = rel_ins;
        }
        char *frag = NULL;
        size_t flen = 0;
        err = read_text_range(book, book->flow0_start + f->pos, book->flow0_start + f->pos + f->len, &frag, &flen);
        if (err == ESP_OK && flen > 0) {
            if (!buf_append(&assembled, &alen, &acap, (const uint8_t *)frag, flen)) {
                free(frag); free(skel); free(assembled); return ESP_ERR_NO_MEM;
            }
        }
        free(frag);
    }
    if (skel_cursor < slen) {
        if (!buf_append(&assembled, &alen, &acap, (const uint8_t *)skel + skel_cursor, slen - skel_cursor)) {
            free(skel); free(assembled); return ESP_ERR_NO_MEM;
        }
    }
    free(skel);
    uint8_t nul = 0;
    if (!buf_append(&assembled, &alen, &acap, &nul, 1)) { free(assembled); return ESP_ERR_NO_MEM; }
    *out_html = (char *)assembled;
    *out_len = alen - 1u;
    return ESP_OK;
}

esp_err_t book_mobi_open(const char *path, book_mobi_t **out) {
    if (!path || !*path || !out || strlen(path) >= sizeof(((book_mobi_t *)0)->source_path)) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return ESP_ERR_NOT_FOUND;

    uint32_t *offsets = NULL;
    uint32_t num_rec = 0, file_size = 0;
    mobi_parsed_hdr_t hdr = {0};
    esp_err_t err = parse_pdb_and_headers(fp, path, &offsets, &num_rec, &file_size, &hdr);
    if (err != ESP_OK) { fclose(fp); return err; }
    if (!hdr.text_rec_count || hdr.text_rec_count > MOBI_MAX_TEXT_RECS ||
        hdr.hdr_rec + 1u + hdr.text_rec_count > num_rec) {
        free(offsets); fclose(fp); return ESP_ERR_INVALID_SIZE;
    }
    if (hdr.compression != 1u && hdr.compression != 2u && hdr.compression != 17480u) {
        free(offsets); fclose(fp); return ESP_ERR_NOT_SUPPORTED;
    }

    book_mobi_t *book = mobi_psram_calloc(1, sizeof(book_mobi_t));
    if (!book) { free(offsets); fclose(fp); return ESP_ERR_NO_MEM; }
    book->fp = fp;
    snprintf(book->source_path, sizeof(book->source_path), "%s", path);
    book->file_size = file_size;
    book->num_records = num_rec;
    book->rec_offsets = offsets;
    book->hdr_rec = hdr.hdr_rec;
    book->compression = hdr.compression;
    book->text_rec_count = hdr.text_rec_count;
    book->text_rec_size = hdr.text_rec_size ? hdr.text_rec_size : 4096u;
    book->extra_flags = hdr.extra_flags;
    book->encoding = hdr.encoding;
    book->file_version = hdr.file_version;
    book->is_kf8 = (hdr.file_version >= 8u);
    book->first_image_idx = hdr.first_image_idx;
    book->cover_rel = hdr.cover_rel;
    book->has_cover = hdr.has_cover;
    book->huff_rec_idx = hdr.huff_rec_idx;
    book->huff_rec_count = hdr.huff_rec_count;
    snprintf(book->title, sizeof(book->title), "%s", hdr.title);
    snprintf(book->author, sizeof(book->author), "%s", hdr.author);

    if (book->compression == 17480u) {
        err = huff_init(book);
        if (err != ESP_OK) { book_mobi_close(book); return err; }
    }

    book->rec_uncomp_off = mobi_psram_calloc((size_t)book->text_rec_count + 1u, sizeof(uint32_t));
    if (!book->rec_uncomp_off) { book_mobi_close(book); return ESP_ERR_NO_MEM; }
    uint32_t acc = 0;
    for (uint16_t r = 0; r < book->text_rec_count; ++r) {
        book->rec_uncomp_off[r] = acc;
        mobi_yield_periodic(r);
        uint8_t *dec = NULL;
        size_t dlen = 0;
        err = decompress_text_record(book, r, &dec, &dlen);
        free(dec);
        if (err != ESP_OK) { book_mobi_close(book); return err; }
        acc += (uint32_t)dlen;
    }
    book->rec_uncomp_off[book->text_rec_count] = acc;
    book->total_text_bytes = acc;
    book->flow0_start = 0;
    book->flow0_end = acc;

    /* Check KF8 FDST flows (Flow 0 = HTML, Flows 1.. = CSS/assets) */
    if (book->is_kf8 && hdr.fdst_rec_idx != UINT32_MAX && hdr.fdst_count >= 1u) {
        uint32_t fdst_abs = resolve_combo_rec(book, hdr.fdst_rec_idx, "FDST");
        if (fdst_abs != UINT32_MAX) {
            uint8_t *fd = NULL;
            size_t flen = 0;
            if (read_record_span(book->fp, book->rec_offsets, book->num_records,
                                 book->file_size, fdst_abs, &fd, &flen, 0) == ESP_OK &&
                flen >= 12u && memcmp(fd, "FDST", 4) == 0) {
                uint32_t nflows = be32(fd + 8);
                if (nflows >= 1u && 12u + (size_t)nflows * 8u <= flen) {
                    uint32_t f0s = be32(fd + 12);
                    uint32_t f0e = be32(fd + 16);
                    if (f0e > f0s && f0e <= book->total_text_bytes) {
                        book->flow0_start = f0s;
                        book->flow0_end = f0e;
                    }
                    uint8_t *css_buf = NULL;
                    size_t css_len = 0, css_cap = 0;
                    for (uint32_t fi = 1u; fi < nflows; ++fi) {
                        uint32_t fs = be32(fd + 12u + (size_t)fi * 8u);
                        uint32_t fe = be32(fd + 16u + (size_t)fi * 8u);
                        if (fe <= fs || fe > book->total_text_bytes || fe - fs > MOBI_MAX_CSS_BYTES) continue;
                        if (css_len + (size_t)(fe - fs) > MOBI_MAX_CSS_BYTES) break;
                        char *flow_txt = NULL;
                        size_t flow_len = 0;
                        if (read_text_range(book, fs, fe, &flow_txt, &flow_len) == ESP_OK && flow_txt) {
                            /* Check if looks like CSS (contains '{' and ':') */
                            if (strchr(flow_txt, '{') && strchr(flow_txt, ':')) {
                                (void)buf_append(&css_buf, &css_len, &css_cap, (const uint8_t *)flow_txt, flow_len);
                            }
                        }
                        free(flow_txt);
                    }
                    book->css = (char *)css_buf;
                    book->css_len = css_len;
                }
            }
            free(fd);
        }
    }

    /* Try KF8 SKEL + FRAG assembly if available; otherwise slice Flow 0 cleanly */
    if (book->is_kf8 && hdr.skel_rec_idx != UINT32_MAX && hdr.frag_rec_idx != UINT32_MAX) {
        uint32_t skel_abs = resolve_combo_rec(book, hdr.skel_rec_idx, "INDX");
        uint32_t frag_abs = resolve_combo_rec(book, hdr.frag_rec_idx, "INDX");
        if (skel_abs != UINT32_MAX && frag_abs != UINT32_MAX) {
            kf8_tbl_ctx_t kctx = {book, 0};
            parse_indx_table(book, skel_abs, NULL, 0, on_skel_entry, &kctx);
            parse_indx_table(book, frag_abs, NULL, 0, on_frag_entry, &kctx);
            if (book->chapter_count > 0 && book->frags && book->frag_count > 0) {
                uint32_t fcursor = 0;
                bool ok = true;
                for (size_t i = 0; i < book->chapter_count; ++i) {
                    book->chapters[i].frag_first = fcursor;
                    if (book->chapters[i].frag_count == 0u || fcursor + book->chapters[i].frag_count > book->frag_count) {
                        ok = false;
                        break;
                    }
                    fcursor += book->chapters[i].frag_count;
                }
                if (ok && fcursor > 0u) {
                    book->uses_skel_frag = true;
                }
            }
            if (!book->uses_skel_frag) {
                for (size_t i = 0; i < book->chapter_count; ++i) free(book->chapters[i].title);
                free(book->chapters); book->chapters = NULL; book->chapter_count = book->chapter_cap = 0;
                free(book->frags); book->frags = NULL; book->frag_count = 0;
            }
        }
    }

    if (!book->uses_skel_frag) {
        err = index_flow_slices(book, book->flow0_start, book->flow0_end);
        if (err != ESP_OK || !book->chapter_count) { book_mobi_close(book); return err != ESP_OK ? err : ESP_ERR_NOT_FOUND; }
    }

    /* Parse NCX INDX TOC if present */
    if (hdr.indx_rec_idx != UINT32_MAX) {
        uint32_t ncx_abs = resolve_combo_rec(book, hdr.indx_rec_idx, "INDX");
        if (ncx_abs != UINT32_MAX) {
            size_t cncx_len = 0;
            uint8_t *cncx = load_indx_cncx(book, ncx_abs, &cncx_len);
            ncx_ctx_t nctx = {book};
            parse_indx_table(book, ncx_abs, cncx, cncx_len, on_ncx_entry, &nctx);
            free(cncx);
        }
    }

    /* Compute approximate logical chapter byte offsets so progress stays proportional */
    if (book->uses_skel_frag) {
        uint32_t off_acc = 0;
        for (size_t i = 0; i < book->chapter_count; ++i) {
            book->chapters[i].start_off = off_acc;
            uint32_t est = book->chapters[i].skel_len;
            for (uint32_t fi = 0; fi < book->chapters[i].frag_count &&
                                  book->chapters[i].frag_first + fi < book->frag_count; ++fi) {
                est += book->frags[book->chapters[i].frag_first + fi].len;
            }
            off_acc += est ? est : 1u;
            book->chapters[i].end_off = off_acc;
        }
        book->total_text_bytes = off_acc;
    } else if (book->flow0_start > 0u) {
        for (size_t i = 0; i < book->chapter_count; ++i) {
            book->chapters[i].start_off -= book->flow0_start;
            book->chapters[i].end_off -= book->flow0_start;
        }
        book->total_text_bytes = book->flow0_end - book->flow0_start;
    }

    *out = book;
    return ESP_OK;
}

void book_mobi_close(book_mobi_t *book) {
    if (!book) return;
    if (book->fp) fclose(book->fp);
    huff_free(&book->huff);
    free(book->rec_offsets);
    free(book->rec_uncomp_off);
    free(book->css);
    if (book->chapters) {
        for (size_t i = 0; i < book->chapter_count; ++i) free(book->chapters[i].title);
        free(book->chapters);
    }
    free(book->frags);
    if (book->navs) {
        for (size_t i = 0; i < book->nav_count; ++i) free(book->navs[i].title);
        free(book->navs);
    }
    free(book);
}

size_t book_mobi_chapter_count(const book_mobi_t *book) {
    return book ? book->chapter_count : 0;
}

size_t book_mobi_navigation_count(book_mobi_t *book) {
    if (!book) return 0;
    return book->nav_count ? book->nav_count : book->chapter_count;
}

size_t book_mobi_navigation_chapter(book_mobi_t *book, size_t position) {
    if (!book) return SIZE_MAX;
    if (book->nav_count) return position < book->nav_count ? book->navs[position].chapter : SIZE_MAX;
    return position < book->chapter_count ? position : SIZE_MAX;
}

esp_err_t book_mobi_navigation_title(book_mobi_t *book, size_t position, char *buf, size_t cap) {
    if (!book || !buf || !cap) return ESP_ERR_INVALID_ARG;
    if (book->nav_count) {
        if (position >= book->nav_count) return ESP_ERR_INVALID_ARG;
        int n = snprintf(buf, cap, "%s", book->navs[position].title);
        return (n >= 0 && (size_t)n < cap) ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    return book_mobi_chapter_title(book, position, buf, cap);
}

const char *book_mobi_navigation_anchor(book_mobi_t *book, size_t position) {
    (void)book; (void)position;
    return NULL;
}

size_t book_mobi_navigation_source_offset(book_mobi_t *book, size_t position) {
    if (!book || !book->nav_count || position >= book->nav_count) return SIZE_MAX;
    return book->navs[position].source_offset;
}

esp_err_t book_mobi_chapter_title(book_mobi_t *book, size_t index, char *buf, size_t cap) {
    if (!book || !buf || !cap || index >= book->chapter_count) return ESP_ERR_INVALID_ARG;
    const char *t = book->chapters[index].title;
    int n = (t && *t) ? snprintf(buf, cap, "%s", t) : snprintf(buf, cap, "第 %zu 章", index + 1u);
    return (n >= 0 && (size_t)n < cap) ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t book_mobi_load_target(book_mobi_t *book, size_t index, const char *anchor,
                                 size_t source_offset, size_t *text_offset, html_text_t *out) {
    if (!book || !out || index >= book->chapter_count) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (text_offset) *text_offset = 0;

    char *html = NULL;
    size_t hlen = 0;
    esp_err_t err = load_chapter_html_raw(book, index, &html, &hlen);
    if (err != ESP_OK) return err;

    err = html_to_blocks_with_css_target(html, hlen, book->css, book->css_len, NULL,
                                         anchor, source_offset, text_offset, out);
    free(html);
    return err;
}

esp_err_t book_mobi_load(book_mobi_t *book, size_t index, html_text_t *out) {
    return book_mobi_load_target(book, index, NULL, SIZE_MAX, NULL, out);
}

esp_err_t book_mobi_image(book_mobi_t *book, size_t chapter, const char *src,
                          uint8_t **data, size_t *size, bool *png) {
    (void)chapter;
    if (!book || !src || !data || !size || !png) return ESP_ERR_INVALID_ARG;
    *data = NULL; *size = 0; *png = false;
    int32_t rec = resolve_mobi_image_record(book, src);
    if (rec < 0) return ESP_ERR_NOT_FOUND;
    uint8_t *buf = NULL;
    size_t len = 0;
    esp_err_t err = read_record_span(book->fp, book->rec_offsets, book->num_records,
                                     book->file_size, (uint32_t)rec, &buf, &len, 0);
    if (err != ESP_OK) return err;
    if (!probe_image_magic(buf, len, png)) {
        free(buf);
        return ESP_ERR_NOT_SUPPORTED;
    }
    *data = buf;
    *size = len;
    return ESP_OK;
}

esp_err_t book_mobi_image_dimensions(book_mobi_t *book, size_t chapter, const char *src,
                                     unsigned *width, unsigned *height) {
    (void)chapter;
    if (!book || !src || !width || !height) return ESP_ERR_INVALID_ARG;
    *width = *height = 0;
    int32_t rec = resolve_mobi_image_record(book, src);
    if (rec < 0) return ESP_ERR_NOT_FOUND;
    uint8_t *head = NULL;
    size_t hlen = 0;
    esp_err_t err = read_record_span(book->fp, book->rec_offsets, book->num_records,
                                     book->file_size, (uint32_t)rec, &head, &hlen, 65536u);
    if (err != ESP_OK) return err;
    bool png = false;
    bool ok = probe_image_magic(head, hlen, &png) && book_image_dimensions(head, hlen, png, width, height);
    free(head);
    if (ok) return ESP_OK;

    uint8_t *full = NULL;
    size_t flen = 0;
    err = book_mobi_image(book, chapter, src, &full, &flen, &png);
    if (err == ESP_OK && !book_image_dimensions(full, flen, png, width, height)) {
        err = ESP_ERR_NOT_SUPPORTED;
    }
    free(full);
    return err;
}

uint32_t book_mobi_total_bytes(const book_mobi_t *book) {
    return book ? book->total_text_bytes : 0;
}

uint32_t book_mobi_chapter_byte_offset(const book_mobi_t *book, size_t index) {
    if (!book || index >= book->chapter_count) return 0;
    return book->chapters[index].start_off;
}

esp_err_t book_mobi_metadata(const char *path, char *title, size_t title_cap,
                             char *author, size_t author_cap) {
    if (title && title_cap) title[0] = 0;
    if (author && author_cap) author[0] = 0;
    if (!path || !*path) return ESP_ERR_INVALID_ARG;
    FILE *fp = fopen(path, "rb");
    if (!fp) return ESP_ERR_NOT_FOUND;

    uint32_t *offsets = NULL;
    uint32_t num_rec = 0, file_size = 0;
    mobi_parsed_hdr_t hdr = {0};
    esp_err_t err = parse_pdb_and_headers(fp, path, &offsets, &num_rec, &file_size, &hdr);
    free(offsets);
    fclose(fp);
    if (err != ESP_OK) return err;
    if (title && title_cap && hdr.title[0]) snprintf(title, title_cap, "%s", hdr.title);
    if (author && author_cap && hdr.author[0]) snprintf(author, author_cap, "%s", hdr.author);
    return (title && title[0]) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t book_mobi_cover_bounded(const char *path, uint8_t **data, size_t *size,
                                  bool *is_png, size_t budget) {
    if (!path || !data || !size || !is_png) return ESP_ERR_INVALID_ARG;
    *data = NULL; *size = 0; *is_png = false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return ESP_ERR_NOT_FOUND;

    uint32_t *offsets = NULL;
    uint32_t num_rec = 0, file_size = 0;
    mobi_parsed_hdr_t hdr = {0};
    esp_err_t err = parse_pdb_and_headers(fp, path, &offsets, &num_rec, &file_size, &hdr);
    if (err != ESP_OK) { free(offsets); fclose(fp); return err; }

    if (hdr.first_image_idx == UINT32_MAX || hdr.first_image_idx >= num_rec) {
        free(offsets); fclose(fp); return ESP_ERR_NOT_FOUND;
    }
    uint32_t rel = hdr.has_cover ? hdr.cover_rel : 0u;
    uint32_t rec = hdr.first_image_idx + rel;
    if (rec >= num_rec) rec = hdr.first_image_idx;

    uint32_t rstart = offsets[rec];
    uint32_t rend = (rec + 1u < num_rec) ? offsets[rec + 1u] : file_size;
    size_t rlen = (rend >= rstart && rend <= file_size) ? (size_t)(rend - rstart) : 0u;
    if (!rlen || rlen > budget) {
        free(offsets); fclose(fp);
        return rlen > budget ? ESP_ERR_NO_MEM : ESP_ERR_NOT_FOUND;
    }

    uint8_t *img = NULL;
    size_t ilen = 0;
    err = read_record_span(fp, offsets, num_rec, file_size, rec, &img, &ilen, 0);
    free(offsets);
    fclose(fp);
    if (err != ESP_OK) return err;
    if (!probe_image_magic(img, ilen, is_png)) {
        free(img);
        return ESP_ERR_NOT_FOUND;
    }
    *data = img;
    *size = ilen;
    return ESP_OK;
}

#if KIIKO_BOARD_METALIO47
esp_err_t book_mobi_suspend_io(book_mobi_t *book) {
    if (!book || !book->fp || book->io_suspended) return ESP_OK;
    if (fstat(fileno(book->fp), &book->io_stat) != 0) return ESP_FAIL;
    int res = fclose(book->fp);
    book->fp = NULL;
    book->io_suspended = true;
    return res == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t book_mobi_resume_io(book_mobi_t *book) {
    if (!book || !book->io_suspended) return ESP_OK;
    FILE *f = fopen(book->source_path, "rb");
    struct stat st;
    if (!f || fstat(fileno(f), &st) != 0 ||
        st.st_size != book->io_stat.st_size || st.st_mtime != book->io_stat.st_mtime) {
        if (f) fclose(f);
        return ESP_FAIL;
    }
    book->fp = f;
    book->io_suspended = false;
    return ESP_OK;
}
#endif
