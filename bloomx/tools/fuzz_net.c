/*
 * tools/fuzz_net.c — libFuzzer harness for the BloomX framed networking layer.
 *
 * The packet header carries a 4-byte length field that is attacker-reachable
 * input; bx_net_header_parse() / bx_net_frame_parse() are the pure functions
 * that validate it (before any allocation) and never longjmp.  This harness
 * feeds them arbitrary bytes and also drives a small in-process parser loop
 * over concatenated frames.
 *
 * Build (clang, libFuzzer + ASan/UBSan):
 *   clang -g -O1 -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
 *       -Isrc -o bloomx_fuzz_net tools/fuzz_net.c src/net.c
 * Run: tools/run_fuzz_net.sh  (or make fuzz-net)
 *
 * What it checks, for every input:
 *   1. header parse accepts or rejects, never crashes or reads out of bounds;
 *   2. an accepted header never has length > BX_NET_MAX_PAYLOAD and a known
 *      type 1..BX_NET_TYPE_MAX;
 *   3. bx_net_frame_parse agrees with the header parse: it succeeds iff
 *      len >= 13 + length, and then payload = buf + 13;
 *   4. header_write -> header_parse round-trips for the parsed fields;
 *   5. a resynchronisation loop: repeatedly parse frames from an offset,
 *      stopping at the first truncated/invalid frame (as the receiver does);
 *   6. bx_net_negotiate() over lists decoded from the input: the result is
 *      always 0 or one of the five standard sizes (512 floor, 65536 ceiling);
 *   7. the Package ACK payload parsers (bx_net_parse_package / _list_part /
 *      _missing_list / _done / _xfer_ok) run on every complete frame's
 *      payload: they never read outside the payload, and any accepted payload
 *      is self-consistent (counts fit the length, part < parts, flags valid);
 *   8. wire constants and type names for codes 1..BX_NET_TYPE_MAX are distinct
 *      and match the documented layout for the package layer (14..19).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "net.h"

static int is_std(uint32_t v) {
    return v == 512u || v == 1024u || v == 4096u || v == 16384u || v == 65536u;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > (1u << 20)) return 0;
    char err[256];

    /* 0/8. package-layer constants and type names are fixed by the wire spec. */
    if (BX_NET_PKG_HDR != 9u || BX_NET_PL_HDR != 15u || BX_NET_ML_HDR != 11u) abort();
    if (BX_NET_PL_MAX_IDS != 16380u || BX_NET_ML_MAX_IDS != 16381u) abort();
    if (BX_NET_PACKAGE != 14 || BX_NET_PACKAGE_LIST != 15 ||
        BX_NET_MISSING_LIST != 16 || BX_NET_DONE != 17 ||
        BX_NET_TRANSFER_OK != 18 || BX_NET_PKG_ACK != 19 ||
        BX_NET_TYPE_MAX != 19) abort();
    {
        static const char *const want[6] = {
            "PACKAGE", "PACKAGE_LIST", "MISSING_LIST",
            "DONE", "TRANSFER_OK", "PKG_ACK"
        };
        for (unsigned t = 1; t <= BX_NET_TYPE_MAX; t++) {
            const char *n = bx_net_type_name(t);
            if (!n || !n[0] || strcmp(n, "UNKNOWN") == 0) abort();
            if (t >= 14 && strcmp(n, want[t - 14]) != 0) abort();
            for (unsigned u = 1; u < t; u++)
                if (strcmp(n, bx_net_type_name(u)) == 0) abort();
        }
    }

    /* 1–3. single header / frame at offset 0 */
    BxFrame f;
    err[0] = '\0';
    int hok = bx_net_header_parse(data, size, &f, err, sizeof(err));
    if (hok) {
        if (f.type < 1 || f.type > BX_NET_TYPE_MAX) abort();
        if (f.length > BX_NET_MAX_PAYLOAD) abort();
        if (strlen(bx_net_type_name(f.type)) == 0) abort();

        /* 4. write/parse round-trip */
        unsigned char out[BX_NET_HEADER_BYTES];
        size_t n = bx_net_header_write(out, f.type, f.tag, f.next_tag, f.length);
        if (n != BX_NET_HEADER_BYTES) abort();
        BxFrame g;
        char e2[128];
        if (!bx_net_header_parse(out, n, &g, e2, sizeof(e2))) abort();
        if (g.type != f.type || g.tag != f.tag || g.next_tag != f.next_tag ||
            g.length != f.length) abort();

        BxFrame ff;
        char e3[128];
        int fok = bx_net_frame_parse(data, size, &ff, e3, sizeof(e3));
        size_t need = (size_t)BX_NET_HEADER_BYTES + (size_t)f.length;
        if (fok) {
            if (size < need) abort();
            if (ff.payload != data + BX_NET_HEADER_BYTES) abort();
            if (ff.length != f.length || ff.type != f.type) abort();
        } else {
            if (size >= need) abort();
        }
    } else {
        BxFrame ff;
        char e3[128];
        if (bx_net_frame_parse(data, size, &ff, e3, sizeof(e3))) abort();
    }

    /* 5. resynchronisation loop over concatenated frames, with the package
       layer payload parsers run on every complete frame (7). */
    size_t off = 0;
    int frames = 0;
    while (off < size && frames < 64) {
        BxFrame h2;
        char e4[128];
        if (!bx_net_header_parse(data + off, size - off, &h2, e4, sizeof(e4)))
            break;
        size_t need = (size_t)BX_NET_HEADER_BYTES + (size_t)h2.length;
        if (size - off < need) break;
        const unsigned char *pl = data + off + BX_NET_HEADER_BYTES;
        uint32_t len = h2.length;
        switch (h2.type) {
            case BX_NET_PACKAGE: {
                uint32_t tid = 0, pid = 0, dlen = 0;
                const unsigned char *d = NULL;
                int ok = bx_net_parse_package(pl, len, &tid, &pid, &d, &dlen);
                if (ok) {
                    if (len < BX_NET_PKG_HDR || pl[0] != 'P') abort();
                    if (d != pl + BX_NET_PKG_HDR) abort();
                    if ((size_t)dlen != (size_t)len - BX_NET_PKG_HDR) abort();
                } else if (len >= BX_NET_PKG_HDR && pl[0] == 'P') {
                    abort();
                }
                break;
            }
            case BX_NET_PACKAGE_LIST: {
                uint32_t tid = 0, part = 0, parts = 0, total = 0, cnt = 0;
                if (bx_net_parse_list_part(pl, len, &tid, &part, &parts,
                                           &total, &cnt)) {
                    if (pl[0] != 'L' || len < BX_NET_PL_HDR) abort();
                    if (parts < 1 || part >= parts) abort();
                    if (cnt > BX_NET_PL_MAX_IDS || total > BX_NET_MAX_PKGS) abort();
                    if ((size_t)BX_NET_PL_HDR + (size_t)cnt * 4u != (size_t)len) abort();
                    if (total == 0 && cnt != 0) abort();
                    if (total > 0 && cnt == 0) abort();
                }
                break;
            }
            case BX_NET_MISSING_LIST: {
                uint32_t tid = 0, part = 0, parts = 0, cnt = 0;
                if (bx_net_parse_missing_list(pl, len, &tid, &part, &parts, &cnt)) {
                    if (pl[0] != 'M' || len < BX_NET_ML_HDR) abort();
                    if (parts < 1 || part >= parts) abort();
                    if (cnt > BX_NET_ML_MAX_IDS) abort();
                    if ((size_t)BX_NET_ML_HDR + (size_t)cnt * 4u != (size_t)len) abort();
                }
                break;
            }
            case BX_NET_DONE: {
                uint32_t fl = 0, tid = 0, tot = 0;
                if (bx_net_parse_done(pl, len, &fl, &tid, &tot)) {
                    if (len != 9u || (fl & ~1u) != 0) abort();
                } else if (len == 9u && (pl[0] & ~1u) == 0) {
                    abort();
                }
                break;
            }
            case BX_NET_TRANSFER_OK: {
                uint32_t tid = 0, tot = 0;
                int ok = bx_net_parse_xfer_ok(pl, len, &tid, &tot);
                if (ok != (len == 8u)) abort();
                break;
            }
            default:
                break;
        }
        off += need;
        frames++;
    }

    /* 6. negotiation from lists decoded out of the input */
    if (size >= 4) {
        uint32_t a[8], b[8];
        int na = 0, nb = 0;
        size_t pos = 0;
        for (int i = 0; i < 8 && pos + 4 <= size; i++, pos += 4) {
            uint32_t v;
            memcpy(&v, data + pos, 4);
            a[na++] = v % 200000u;   /* includes 0, non-standard, > ceiling */
        }
        for (int i = 0; i < 8 && pos + 4 <= size; i++, pos += 4) {
            uint32_t v;
            memcpy(&v, data + pos, 4);
            b[nb++] = v % 200000u;
        }
        uint32_t chosen = 12345;
        int got = bx_net_negotiate(a, na, b, nb, &chosen);
        if (got) {
            if (!is_std(chosen)) abort();
            if (chosen < BX_NET_MIN_CHUNK || chosen > BX_NET_MAX_PAYLOAD) abort();
            int in_a = 0, in_b = 0;
            for (int i = 0; i < na; i++) if (a[i] == chosen) in_a = 1;
            for (int i = 0; i < nb; i++) if (b[i] == chosen) in_b = 1;
            if (!in_a || !in_b) abort();
            for (int i = 0; i < na; i++)
                for (int j = 0; j < nb; j++)
                    if (a[i] == b[j] && is_std(a[i]) && a[i] > chosen) abort();
        } else {
            if (chosen != 12345) abort();  /* untouched on failure */
            for (int i = 0; i < na; i++)
                for (int j = 0; j < nb; j++)
                    if (a[i] == b[j] && is_std(a[i])) abort();
        }
    }
    return 0;
}
