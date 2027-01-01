#include "tools.h"
#include "json.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static bool is_binary_buf(const char *buf, size_t len) {
    size_t check = len > 4096 ? 4096 : len;
    for (size_t i = 0; i < check; i++) {
        if (buf[i] == '\0') return true;
    }
    return false;
}

static bool should_skip_dir(const char *name) {
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, "node_modules") == 0 ||
           strcmp(name, "target") == 0 || strcmp(name, "dist") == 0 ||
           strcmp(name, ".next") == 0 || strcmp(name, "__pycache__") == 0;
}

static char *err_str(const char *fmt, const char *arg) {
    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, fmt, arg ? arg : "");
    return sb_take(&sb);
}

/* ---------- write scope (PI_WRITE_SCOPE) ---------- */

/* When PI_WRITE_SCOPE is set (newline-separated allowed paths, set by the
 * subagent write_paths feature), allow a write only when resolved_full equals
 * an entry or lives underneath one. Returns true when allowed. */
static bool check_write_scope(const char *resolved_full, char **err_out) {
    if (err_out) *err_out = NULL;
    const char *scope = getenv("PI_WRITE_SCOPE");
    if (!scope || !scope[0]) return true;
    if (!resolved_full || !resolved_full[0]) return true;

    bool allowed = false;
    const char *p = scope;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t elen = nl ? (size_t)(nl - p) : strlen(p);
        if (elen > 0) {
            size_t flen = strlen(resolved_full);
            if (flen == elen && strncmp(resolved_full, p, elen) == 0) {
                allowed = true;
                break;
            }
            if (flen > elen && strncmp(resolved_full, p, elen) == 0 && resolved_full[elen] == '/') {
                allowed = true;
                break;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (allowed) return true;
    if (err_out) {
        StrBuf sb;
        sb_init(&sb);
        sb_printf(&sb, "write_paths scope violation: '%s' is outside allowed write_paths", resolved_full);
        *err_out = sb_take(&sb);
    }
    return false;
}

/* ---------- read ---------- */
static unsigned g_img_crop_seq = 0;

static bool pi_image_transform(
    const char *src_path,
    bool has_crop, int cx, int cy, int cw, int ch,
    int max_dim,
    char *out_tmp_path, size_t out_cap,
    unsigned *out_w, unsigned *out_h,
    char *err_buf, size_t err_cap
) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!src_path || !out_tmp_path || out_cap < 48) return false;

    unsigned seq = ++g_img_crop_seq;
    int fd = -1;
    for (int attempt = 0; attempt < 32 && fd < 0; attempt++) {
        snprintf(out_tmp_path, out_cap, "/tmp/pi_img_crop_%ld_%u.png", (long)getpid(), seq + (unsigned)attempt);
        fd = open(out_tmp_path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    }
    if (fd < 0) {
        if (err_buf) snprintf(err_buf, err_cap, "cannot create temp image file");
        return false;
    }
    close(fd);

    static const char *kPyScript =
        "import os, struct, subprocess, sys, zlib\n"
        "src, dst = sys.argv[1], sys.argv[2]\n"
        "has_crop = sys.argv[3] == '1'\n"
        "cx, cy, cw, ch, max_dim = map(int, sys.argv[4:9])\n"
        "def png_dims(p):\n"
        "    with open(p, 'rb') as f: h = f.read(24)\n"
        "    return struct.unpack('>II', h[16:24]) if len(h) >= 24 and h[:8] == b'\\x89PNG\\r\\n\\x1a\\n' else (0, 0)\n"
        "def try_pil():\n"
        "    from PIL import Image\n"
        "    im = Image.open(src)\n"
        "    if has_crop:\n"
        "        W, H = im.size\n"
        "        x1, y1 = min(cx, W), min(cy, H)\n"
        "        x2, y2 = min(cx + cw, W), min(cy + ch, H)\n"
        "        if x2 <= x1 or y2 <= y1: raise ValueError('crop box outside image')\n"
        "        im = im.crop((x1, y1, x2, y2))\n"
        "    if max_dim > 0 and max(im.size) > max_dim:\n"
        "        im.thumbnail((max_dim, max_dim))\n"
        "    im.save(dst, format='PNG')\n"
        "    return im.size\n"
        "def try_sips():\n"
        "    if sys.platform != 'darwin' or not os.path.exists('/usr/bin/sips'): return None\n"
        "    subprocess.run(['/usr/bin/sips', '-s', 'format', 'png', src, '--out', dst], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)\n"
        "    if has_crop:\n"
        "        subprocess.run(['/usr/bin/sips', '--cropOffset', str(cy), str(cx), '-c', str(ch), str(cw), dst], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)\n"
        "    if max_dim > 0:\n"
        "        w, h = png_dims(dst)\n"
        "        if max(w, h) > max_dim:\n"
        "            subprocess.run(['/usr/bin/sips', '-Z', str(max_dim), dst], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)\n"
        "    return png_dims(dst)\n"
        "def pure_png():\n"
        "    raw = open(src, 'rb').read()\n"
        "    if raw[:8] != b'\\x89PNG\\r\\n\\x1a\\n': raise ValueError('install Pillow (PIL) to crop/resize non-PNG images')\n"
        "    pos, idat, plte, trns = 8, bytearray(), None, None\n"
        "    W = H = bd = ct = il = 0\n"
        "    while pos + 8 <= len(raw):\n"
        "        ln, tp = struct.unpack('>I4s', raw[pos:pos+8]); pos += 8\n"
        "        data = raw[pos:pos+ln]; pos += ln + 4\n"
        "        if tp == b'IHDR': W, H, bd, ct, _, _, il = struct.unpack('>IIBBBBB', data)\n"
        "        elif tp == b'PLTE': plte = data\n"
        "        elif tp == b'tRNS': trns = data\n"
        "        elif tp == b'IDAT': idat.extend(data)\n"
        "        elif tp == b'IEND': break\n"
        "    if bd != 8 or il != 0: raise ValueError('unsupported PNG bit depth/interlace without Pillow')\n"
        "    ch_map = {0:1, 2:3, 3:1, 4:2, 6:4}\n"
        "    bpp = ch_map[ct]; stride = W * bpp\n"
        "    dec = zlib.decompress(bytes(idat))\n"
        "    rows = bytearray(H * stride); prev = bytes(stride)\n"
        "    for y in range(H):\n"
        "        ft = dec[y * (stride + 1)]\n"
        "        row = bytearray(dec[y * (stride + 1) + 1 : (y + 1) * (stride + 1)])\n"
        "        if ft == 1:\n"
        "            for i in range(bpp, stride): row[i] = (row[i] + row[i - bpp]) & 255\n"
        "        elif ft == 2:\n"
        "            for i in range(stride): row[i] = (row[i] + prev[i]) & 255\n"
        "        elif ft == 3:\n"
        "            for i in range(stride):\n"
        "                a = row[i - bpp] if i >= bpp else 0\n"
        "                row[i] = (row[i] + ((a + prev[i]) >> 1)) & 255\n"
        "        elif ft == 4:\n"
        "            for i in range(stride):\n"
        "                a = row[i - bpp] if i >= bpp else 0; b = prev[i]; c = prev[i - bpp] if i >= bpp else 0\n"
        "                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)\n"
        "                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)\n"
        "                row[i] = (row[i] + pr) & 255\n"
        "        rows[y * stride : (y + 1) * stride] = row; prev = row\n"
        "    rgba = bytearray(W * H * 4)\n"
        "    if ct == 6: rgba[:] = rows\n"
        "    elif ct == 2:\n"
        "        for i in range(W * H):\n"
        "            rgba[i*4:i*4+3] = rows[i*3:i*3+3]; rgba[i*4+3] = 255\n"
        "    elif ct == 0:\n"
        "        for i in range(W * H):\n"
        "            v = rows[i]; rgba[i*4:i*4+4] = bytes((v, v, v, 255))\n"
        "    elif ct == 4:\n"
        "        for i in range(W * H):\n"
        "            v, a = rows[i*2], rows[i*2+1]; rgba[i*4:i*4+4] = bytes((v, v, v, a))\n"
        "    elif ct == 3 and plte is not None:\n"
        "        for i in range(W * H):\n"
        "            idx = rows[i]; r, g, b = plte[idx*3:idx*3+3]; a = trns[idx] if (trns and idx < len(trns)) else 255\n"
        "            rgba[i*4:i*4+4] = bytes((r, g, b, a))\n"
        "    x1, y1, x2, y2 = (min(cx, W), min(cy, H), min(cx + cw, W), min(cy + ch, H)) if has_crop else (0, 0, W, H)\n"
        "    if x2 <= x1 or y2 <= y1: raise ValueError('crop box outside image')\n"
        "    nw, nh = x2 - x1, y2 - y1\n"
        "    crop = bytearray(nw * nh * 4)\n"
        "    for y in range(nh):\n"
        "        s0 = ((y1 + y) * W + x1) * 4\n"
        "        crop[y*nw*4:(y+1)*nw*4] = rgba[s0:s0+nw*4]\n"
        "    if max_dim > 0 and max(nw, nh) > max_dim:\n"
        "        if nw >= nh: dw, dh = max_dim, max(1, round(nh * max_dim / nw))\n"
        "        else: dh, dw = max_dim, max(1, round(nw * max_dim / nh))\n"
        "        scaled = bytearray(dw * dh * 4)\n"
        "        for y in range(dh):\n"
        "            sy = min(nh - 1, (y * nh) // dh)\n"
        "            for x in range(dw):\n"
        "                sx = min(nw - 1, (x * nw) // dw)\n"
        "                si, di = (sy * nw + sx) * 4, (y * dw + x) * 4\n"
        "                scaled[di:di+4] = crop[si:si+4]\n"
        "        crop, nw, nh = scaled, dw, dh\n"
        "    def chunk(t, d):\n"
        "        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)\n"
        "    out_raw = bytearray()\n"
        "    for y in range(nh):\n"
        "        out_raw.append(0); out_raw.extend(crop[y*nw*4:(y+1)*nw*4])\n"
        "    png = b'\\x89PNG\\r\\n\\x1a\\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', nw, nh, 8, 6, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(bytes(out_raw), 6)) + chunk(b'IEND', b'')\n"
        "    open(dst, 'wb').write(png)\n"
        "    return (nw, nh)\n"
        "res = None\n"
        "try:\n"
        "    res = try_pil()\n"
        "except Exception:\n"
        "    res = None\n"
        "if res is None:\n"
        "    try:\n"
        "        res = try_sips()\n"
        "    except Exception:\n"
        "        res = None\n"
        "if res is None:\n"
        "    res = pure_png()\n"
        "print(f'{res[0]} {res[1]}')\n";

    char cx_s[16], cy_s[16], cw_s[16], ch_s[16], md_s[16];
    snprintf(cx_s, sizeof(cx_s), "%d", cx);
    snprintf(cy_s, sizeof(cy_s), "%d", cy);
    snprintf(cw_s, sizeof(cw_s), "%d", cw);
    snprintf(ch_s, sizeof(ch_s), "%d", ch);
    snprintf(md_s, sizeof(md_s), "%d", max_dim);

    int out_p[2], err_p[2];
    if (pipe(out_p) != 0) {
        unlink(out_tmp_path);
        if (err_buf) snprintf(err_buf, err_cap, "pipe() failed");
        return false;
    }
    if (pipe(err_p) != 0) {
        close(out_p[0]); close(out_p[1]);
        unlink(out_tmp_path);
        if (err_buf) snprintf(err_buf, err_cap, "pipe() failed");
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        unlink(out_tmp_path);
        if (err_buf) snprintf(err_buf, err_cap, "fork() failed");
        return false;
    }
    if (pid == 0) {
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        char *argv[] = {
            (char *)"python3", (char *)"-c", (char *)kPyScript,
            (char *)src_path, (char *)out_tmp_path,
            (char *)(has_crop ? "1" : "0"),
            cx_s, cy_s, cw_s, ch_s, md_s,
            NULL
        };
        execvp("python3", argv);
        _exit(127);
    }
    close(out_p[1]);
    close(err_p[1]);

    char obuf[128] = {0}, ebuf[512] = {0};
    ssize_t on = 0, en = 0, r;
    while (on < (ssize_t)sizeof(obuf) - 1 && (r = read(out_p[0], obuf + on, sizeof(obuf) - 1 - (size_t)on)) > 0) on += r;
    while (en < (ssize_t)sizeof(ebuf) - 1 && (r = read(err_p[0], ebuf + en, sizeof(ebuf) - 1 - (size_t)en)) > 0) en += r;
    close(out_p[0]);
    close(err_p[0]);

    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        unlink(out_tmp_path);
        while (en > 0 && (ebuf[en - 1] == '\n' || ebuf[en - 1] == '\r')) ebuf[--en] = '\0';
        const char *last = strrchr(ebuf, '\n');
        last = last ? last + 1 : ebuf;
        if (err_buf) snprintf(err_buf, err_cap, "image crop/resize failed: %s", last[0] ? last : "python3 unavailable");
        return false;
    }

    unsigned w = 0, h = 0;
    if (sscanf(obuf, "%u %u", &w, &h) != 2 || w == 0 || h == 0) {
        unlink(out_tmp_path);
        if (err_buf) snprintf(err_buf, err_cap, "image crop/resize produced invalid dimensions");
        return false;
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return true;
}

char *pi_tool_read(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *raw_path = json_get_str(args, "path", NULL);
    if (!raw_path || !raw_path[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameter 'path'");
    }
    int offset = (int)json_get_num(args, "offset", 1);
    int limit = (int)json_get_num(args, "limit", 2000);
    if (offset < 1) offset = 1;
    if (limit < 1) limit = 2000;

    bool has_crop = false;
    int crop_x = 0, crop_y = 0, crop_w = 0, crop_h = 0;
    JsonVal *crop_val = json_obj_get(args, "crop");
    if (crop_val) {
        if (crop_val->type != JSON_ARR || json_arr_len(crop_val) != 4) {
            json_free(args);
            if (is_error) *is_error = true;
            return pi_strdup("parameter 'crop' must be [x, y, w, h]");
        }
        crop_x = (int)json_arr_get(crop_val, 0)->num_val;
        crop_y = (int)json_arr_get(crop_val, 1)->num_val;
        crop_w = (int)json_arr_get(crop_val, 2)->num_val;
        crop_h = (int)json_arr_get(crop_val, 3)->num_val;
        if (crop_x < 0 || crop_y < 0 || crop_w <= 0 || crop_h <= 0) {
            json_free(args);
            if (is_error) *is_error = true;
            return pi_strdup("parameter 'crop' requires x>=0, y>=0, w>0, h>0");
        }
        has_crop = true;
    }
    int max_dim = (int)json_get_num(args, "max_dim", 0);
    if (max_dim < 0) max_dim = 0;
    if (max_dim > 8192) max_dim = 8192;

    char *full = pi_path_resolve(cwd, raw_path);
    json_free(args);

    if (pi_is_dir(full)) {
        char *r = err_str("'%s' is a directory; use ls instead", full);
        free(full);
        if (is_error) *is_error = true;
        return r;
    }

    FILE *f = fopen(full, "rb");
    if (!f) {
        char *r = err_str("cannot read file '%s'", full);
        free(full);
        if (is_error) *is_error = true;
        return r;
    }

    /* Detect image magic bytes (PNG/JPEG/WebP/GIF) before generic binary rejection. */
    {
        unsigned char hdr[32];
        size_t hn = fread(hdr, 1, sizeof(hdr), f);
        const char *img_mime = NULL;
        unsigned img_w = 0, img_h = 0;
        if (hn >= 8 && hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G' &&
            hdr[4] == 0x0D && hdr[5] == 0x0A && hdr[6] == 0x1A && hdr[7] == 0x0A) {
            img_mime = "image/png";
            if (hn >= 24) {
                img_w = ((unsigned)hdr[16] << 24) | ((unsigned)hdr[17] << 16) | ((unsigned)hdr[18] << 8) | (unsigned)hdr[19];
                img_h = ((unsigned)hdr[20] << 24) | ((unsigned)hdr[21] << 16) | ((unsigned)hdr[22] << 8) | (unsigned)hdr[23];
            }
        } else if (hn >= 3 && hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF) {
            img_mime = "image/jpeg";
        } else if (hn >= 6 && (memcmp(hdr, "GIF87a", 6) == 0 || memcmp(hdr, "GIF89a", 6) == 0)) {
            img_mime = "image/gif";
            if (hn >= 10) {
                img_w = (unsigned)hdr[6] | ((unsigned)hdr[7] << 8);
                img_h = (unsigned)hdr[8] | ((unsigned)hdr[9] << 8);
            }
        } else if (hn >= 12 && memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WEBP", 4) == 0) {
            img_mime = "image/webp";
        }
        if (img_mime) {
            struct stat st;
            long long fsz = (fstat(fileno(f), &st) == 0) ? (long long)st.st_size : 0;
            fclose(f);
            if (has_crop || max_dim > 0) {
                char tmp_path[128];
                unsigned out_w = 0, out_h = 0;
                char terr[256] = {0};
                if (!pi_image_transform(full, has_crop, crop_x, crop_y, crop_w, crop_h, max_dim,
                                        tmp_path, sizeof(tmp_path), &out_w, &out_h, terr, sizeof(terr))) {
                    free(full);
                    if (is_error) *is_error = true;
                    return pi_strdup(terr[0] ? terr : "failed to crop/resize image");
                }
                struct stat ost;
                long long osz = (stat(tmp_path, &ost) == 0) ? (long long)ost.st_size : 0;
                if (osz > 5LL * 1024 * 1024) {
                    unlink(tmp_path);
                    StrBuf eb; sb_init(&eb);
                    sb_printf(&eb, "transformed image '%s' is %.1f MB (exceeds 5 MB limit); lower max_dim or crop tighter",
                        full, (double)osz / (1024.0 * 1024.0));
                    free(full);
                    if (is_error) *is_error = true;
                    return sb_take(&eb);
                }
                StrBuf ib;
                sb_init(&ib);
                sb_printf(&ib, "[image: %s (image/png", full);
                if (img_w > 0 && img_h > 0) sb_printf(&ib, ", orig %ux%u -> %ux%u", img_w, img_h, out_w, out_h);
                else sb_printf(&ib, ", %ux%u", out_w, out_h);
                if (has_crop) sb_printf(&ib, ", crop=[%d,%d,%d,%d]", crop_x, crop_y, crop_w, crop_h);
                if (max_dim > 0) sb_printf(&ib, ", max_dim=%d", max_dim);
                sb_printf(&ib, ", %lld bytes)]\n[pi-image:image/png:%s]", osz, tmp_path);
                free(full);
                return sb_take(&ib);
            }
            if (fsz > 5LL * 1024 * 1024) {
                StrBuf eb; sb_init(&eb);
                sb_printf(&eb, "image '%s' is %.1f MB (exceeds 5 MB limit); pass max_dim or crop to shrink it",
                    full, (double)fsz / (1024.0 * 1024.0));
                free(full);
                if (is_error) *is_error = true;
                return sb_take(&eb);
            }
            StrBuf ib;
            sb_init(&ib);
            if (img_w > 0 && img_h > 0) {
                sb_printf(&ib, "[image: %s (%s, %ux%u, %lld bytes)]\n[pi-image:%s:%s]",
                    full, img_mime, img_w, img_h, fsz, img_mime, full);
            } else {
                sb_printf(&ib, "[image: %s (%s, %lld bytes)]\n[pi-image:%s:%s]",
                    full, img_mime, fsz, img_mime, full);
            }
            free(full);
            return sb_take(&ib);
        }
        fseek(f, 0, SEEK_SET);
    }
    free(full);

    StrBuf out;
    sb_init(&out);
    int line_no = 1;
    int shown = 0;
    bool truncated = false;
    bool is_bin = false;
    bool checked_bin = false;
    const size_t max_bytes = 50 * 1024;
    size_t bin_probe = 0;
    StrBuf cur_line;
    sb_init(&cur_line);
    char buf[8192];
    size_t n;

    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && !truncated && !is_bin) {
        if (!checked_bin) {
            size_t avail = n;
            if (bin_probe + avail > 4096) avail = 4096 - bin_probe;
            for (size_t k = 0; k < avail; k++) {
                if (buf[k] == '\0') { is_bin = true; break; }
            }
            bin_probe += avail;
            if (bin_probe >= 4096) checked_bin = true;
            if (is_bin) break;
        }
        for (size_t i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                if (line_no >= offset) {
                    if (shown >= limit || out.len + cur_line.len + 16 > max_bytes) {
                        truncated = true;
                        break;
                    }
                    sb_printf(&out, "%d: ", line_no);
                    if (cur_line.len > 0) sb_putn(&out, cur_line.data, cur_line.len);
                    sb_putc(&out, '\n');
                    shown++;
                }
                sb_reset(&cur_line);
                line_no++;
            } else if (line_no >= offset && cur_line.len < max_bytes + 32) {
                sb_putc(&cur_line, buf[i]);
            }
        }
    }
    if (!truncated && !is_bin && cur_line.len > 0 && line_no >= offset) {
        if (shown >= limit || out.len + cur_line.len + 16 > max_bytes) {
            truncated = true;
        } else {
            sb_printf(&out, "%d: ", line_no);
            sb_putn(&out, cur_line.data, cur_line.len);
            sb_putc(&out, '\n');
            shown++;
        }
    }
    sb_free(&cur_line);
    fclose(f);

    if (is_bin) {
        sb_free(&out);
        if (is_error) *is_error = true;
        return pi_strdup("binary file detected; refusing to dump raw bytes");
    }

    if (truncated) {
        sb_printf(&out, "... (truncated at line %d; pass offset=%d to continue)\n", line_no, line_no);
    } else if (shown == 0 && offset > 1) {
        sb_printf(&out, "(offset %d is past end of file; total lines: %d)\n", offset, line_no - 1);
    }
    return sb_take(&out);
}

/* ---------- write ---------- */
char *pi_tool_write(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *raw_path = json_get_str(args, "path", NULL);
    const char *content = json_get_str(args, "content", NULL);
    if (!raw_path || !raw_path[0] || !content) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameters 'path' and 'content'");
    }

    char *full = pi_path_resolve(cwd, raw_path);
    char *scope_err = NULL;
    if (!check_write_scope(full, &scope_err)) {
        free(full);
        json_free(args);
        if (is_error) *is_error = true;
        return scope_err ? scope_err : pi_strdup("write_paths scope violation");
    }
    size_t len = strlen(content);
    bool ok = pi_write_file(full, content, len);
    int lines = 0;
    for (size_t i = 0; i < len; i++) if (content[i] == '\n') lines++;
    if (len > 0 && content[len - 1] != '\n') lines++;

    StrBuf out;
    sb_init(&out);
    if (ok) {
        sb_printf(&out, "Wrote %zu bytes (%d lines) to %s", len, lines, full);
    } else {
        if (is_error) *is_error = true;
        sb_printf(&out, "Failed to write %s: %s", full, strerror(errno));
    }
    free(full);
    json_free(args);
    return sb_take(&out);
}

/* ---------- edit ---------- */
static char *apply_single_edit(char *content, size_t len, const char *old_text, const char *new_text, size_t *new_len_out, int *line_out, char **err_out) {
    if (!old_text || !old_text[0]) {
        *err_out = pi_strdup("'old_text' must not be empty");
        return NULL;
    }
    size_t old_len = strlen(old_text);
    size_t matches = 0;
    const char *first_match = NULL;
    const char *scan = content;
    while ((scan = strstr(scan, old_text)) != NULL) {
        if (!first_match) first_match = scan;
        matches++;
        scan += old_len;
    }
    if (matches == 0) {
        *err_out = pi_strdup("edit failed: old_text not found in file");
        return NULL;
    }
    if (matches > 1) {
        StrBuf e; sb_init(&e);
        sb_printf(&e, "edit failed: old_text matched %zu times (must be unique; add more context)", matches);
        *err_out = sb_take(&e);
        return NULL;
    }
    size_t prefix_len = (size_t)(first_match - content);
    size_t rep_len = strlen(new_text);
    if (line_out) {
        int start_line = 1;
        for (size_t i = 0; i < prefix_len; i++) if (content[i] == '\n') start_line++;
        *line_out = start_line;
    }
    StrBuf updated;
    sb_init(&updated);
    sb_putn(&updated, content, prefix_len);
    sb_putn(&updated, new_text, rep_len);
    sb_putn(&updated, first_match + old_len, len - prefix_len - old_len);
    if (new_len_out) *new_len_out = updated.len;
    return sb_take(&updated);
}

char *pi_tool_edit(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *raw_path = json_get_str(args, "path", NULL);
    if (!raw_path || !raw_path[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameter 'path'");
    }

    JsonVal *edits_arr = json_obj_get(args, "edits");
    if (edits_arr && edits_arr->type == JSON_ARR && json_arr_len(edits_arr) > 0) {
        char *full = pi_path_resolve(cwd, raw_path);
        char *scope_err = NULL;
        if (!check_write_scope(full, &scope_err)) {
            free(full);
            json_free(args);
            if (is_error) *is_error = true;
            return scope_err ? scope_err : pi_strdup("write_paths scope violation");
        }
        size_t len = 0;
        char *content = pi_read_file(full, &len);
        if (!content) {
            char *r = err_str("cannot read file '%s'", full);
            free(full);
            json_free(args);
            if (is_error) *is_error = true;
            return r;
        }
        size_t count = json_arr_len(edits_arr);
        for (size_t i = 0; i < count; i++) {
            JsonVal *it = json_arr_get(edits_arr, i);
            const char *ot = json_get_str(it, "old_text", NULL);
            if (!ot) ot = json_get_str(it, "oldText", NULL);
            const char *nt = json_get_str(it, "new_text", NULL);
            if (!nt) nt = json_get_str(it, "newText", NULL);
            if (!ot || !nt) {
                free(content); free(full); json_free(args);
                if (is_error) *is_error = true;
                return pi_strdup("each entry in 'edits' requires oldText/old_text and newText/new_text");
            }
            char *err = NULL;
            size_t next_len = 0;
            char *next = apply_single_edit(content, len, ot, nt, &next_len, NULL, &err);
            free(content);
            if (!next) {
                free(full); json_free(args);
                if (is_error) *is_error = true;
                return err;
            }
            content = next;
            len = next_len;
        }
        bool ok = pi_write_file(full, content, len);
        free(content);
        StrBuf out; sb_init(&out);
        if (!ok) {
            if (is_error) *is_error = true;
            sb_printf(&out, "failed to write updated file %s", full);
        } else {
            sb_printf(&out, "Applied %zu edit%s to %s", count, count == 1 ? "" : "s", full);
        }
        free(full);
        json_free(args);
        return sb_take(&out);
    }

    const char *old_text = json_get_str(args, "old_text", NULL);
    if (!old_text) old_text = json_get_str(args, "oldText", NULL);
    const char *new_text = json_get_str(args, "new_text", NULL);
    if (!new_text) new_text = json_get_str(args, "newText", NULL);

    if (!old_text || !new_text) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameters 'path', 'old_text', 'new_text'");
    }

    char *full = pi_path_resolve(cwd, raw_path);
    char *scope_err = NULL;
    if (!check_write_scope(full, &scope_err)) {
        free(full);
        json_free(args);
        if (is_error) *is_error = true;
        return scope_err ? scope_err : pi_strdup("write_paths scope violation");
    }
    size_t len = 0;
    char *content = pi_read_file(full, &len);
    if (!content) {
        char *r = err_str("cannot read file '%s'", full);
        free(full);
        json_free(args);
        if (is_error) *is_error = true;
        return r;
    }

    int start_line = 1;
    char *err = NULL;
    size_t updated_len = 0;
    char *updated = apply_single_edit(content, len, old_text, new_text, &updated_len, &start_line, &err);
    free(content);
    if (!updated) {
        free(full);
        json_free(args);
        if (is_error) *is_error = true;
        return err;
    }

    bool ok = pi_write_file(full, updated, updated_len);
    free(updated);

    StrBuf out;
    sb_init(&out);
    if (!ok) {
        if (is_error) *is_error = true;
        sb_printf(&out, "failed to write updated file %s", full);
    } else {
        sb_printf(&out, "Edited %s at line %d\n--- old\n%s\n+++ new\n%s", full, start_line, old_text, new_text);
    }
    free(full);
    json_free(args);
    return sb_take(&out);
}

/* ---------- bash ---------- */
#define BASH_HEAD_CAP 4096
#define BASH_TAIL_CAP (32 * 1024)
#define BASH_MAX_OUT (30 * 1024)

typedef struct BashCap {
    StrBuf head;
    char tail[BASH_TAIL_CAP];
    size_t tail_pos;
    size_t tail_len;
    size_t total_bytes;
} BashCap;

static void bash_cap_init(BashCap *c) {
    sb_init(&c->head);
    c->tail_pos = 0;
    c->tail_len = 0;
    c->total_bytes = 0;
}

static void bash_cap_append(BashCap *c, const char *data, size_t n) {
    if (!c || !data || n == 0) return;
    c->total_bytes += n;
    if (c->head.len < BASH_HEAD_CAP) {
        size_t room = BASH_HEAD_CAP - c->head.len;
        size_t take = n < room ? n : room;
        sb_putn(&c->head, data, take);
    }
    if (n >= BASH_TAIL_CAP) {
        memcpy(c->tail, data + (n - BASH_TAIL_CAP), BASH_TAIL_CAP);
        c->tail_pos = 0;
        c->tail_len = BASH_TAIL_CAP;
    } else {
        size_t first = BASH_TAIL_CAP - c->tail_pos;
        if (first >= n) {
            memcpy(c->tail + c->tail_pos, data, n);
            c->tail_pos += n;
            if (c->tail_pos == BASH_TAIL_CAP) c->tail_pos = 0;
        } else {
            memcpy(c->tail + c->tail_pos, data, first);
            memcpy(c->tail, data + first, n - first);
            c->tail_pos = n - first;
        }
        if (c->tail_len + n > BASH_TAIL_CAP) c->tail_len = BASH_TAIL_CAP;
        else c->tail_len += n;
    }
}

static char *format_bash_output(BashCap *cap, bool timed_out, bool aborted, int exit_code, int timeout_ms, bool *is_error) {
    StrBuf out;
    sb_init(&out);
    if (cap->total_bytes > BASH_MAX_OUT) {
        size_t head_len = cap->head.len > BASH_HEAD_CAP ? BASH_HEAD_CAP : cap->head.len;
        size_t want_tail = BASH_MAX_OUT - head_len;
        if (want_tail > cap->tail_len) want_tail = cap->tail_len;
        if (head_len > 0) sb_putn(&out, cap->head.data, head_len);
        sb_printf(&out, "\n... (truncated %zu bytes) ...\n", cap->total_bytes - (head_len + want_tail));
        if (want_tail > 0) {
            size_t start = (cap->tail_pos + BASH_TAIL_CAP - want_tail) % BASH_TAIL_CAP;
            size_t first = BASH_TAIL_CAP - start;
            if (first >= want_tail) {
                sb_putn(&out, cap->tail + start, want_tail);
            } else {
                sb_putn(&out, cap->tail + start, first);
                sb_putn(&out, cap->tail, want_tail - first);
            }
        }
    } else if (cap->total_bytes > 0) {
        size_t len = cap->tail_len;
        if (len > 0) {
            size_t start = (cap->tail_pos + BASH_TAIL_CAP - len) % BASH_TAIL_CAP;
            size_t first = BASH_TAIL_CAP - start;
            if (first >= len) {
                sb_putn(&out, cap->tail + start, len);
            } else {
                sb_putn(&out, cap->tail + start, first);
                sb_putn(&out, cap->tail, len - first);
            }
        }
    }
    sb_free(&cap->head);

    if (timed_out) {
        sb_printf(&out, "\n[timed out after %d ms]", timeout_ms);
        if (is_error) *is_error = true;
    } else if (aborted) {
        sb_puts(&out, "\n[aborted]");
        if (is_error) *is_error = true;
    } else if (exit_code != 0) {
        sb_printf(&out, "\n[exit code %d]", exit_code);
        if (is_error) *is_error = true;
    } else if (out.len == 0) {
        sb_puts(&out, "(no output)");
    }
    return sb_take(&out);
}

static bool parse_bash_args(const char *args_json, char **cmd_out, int *timeout_out, char **err_out) {
    *cmd_out = NULL;
    *timeout_out = 30000;
    *err_out = NULL;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) {
        *err_out = pi_strdup(jerr);
        return false;
    }
    const char *command = json_get_str(args, "command", NULL);
    int timeout_ms = (int)json_get_num(args, "timeout_ms", 30000);
    if (timeout_ms < 500) timeout_ms = 500;
    if (timeout_ms > 300000) timeout_ms = 300000;
    *timeout_out = timeout_ms;
    if (!command || !command[0]) {
        json_free(args);
        *err_out = pi_strdup("missing required parameter 'command'");
        return false;
    }
    *cmd_out = pi_strdup(command);
    json_free(args);
    return true;
}

typedef struct BashProc {
    size_t job_idx;
    pid_t pid;
    int fd;
    int64_t t0;
    int64_t deadline;
    int timeout_ms;
    bool timed_out;
    bool aborted;
    BashCap cap;
} BashProc;

#define MAX_CONCURRENT_BASH 16

static bool spawn_bash_proc(const char *cwd, size_t job_idx, char *cmd, int timeout_ms, BashProc *p, char **err_out) {
    int fds[2];
    if (pipe(fds) != 0) {
        if (err_out) *err_out = pi_strdup("pipe() failed");
        return false;
    }
    /* Prevent sibling children from inheriting each other's pipe FDs. */
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        if (err_out) *err_out = pi_strdup("fork() failed");
        return false;
    }
    if (pid == 0) {
        if (setsid() < 0) (void)setpgid(0, 0);
        if (cwd && cwd[0]) { int cr = chdir(cwd); (void)cr; }
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[0]);
        close(fds[1]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }

    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    memset(p, 0, sizeof(*p));
    p->job_idx = job_idx;
    p->pid = pid;
    p->fd = fds[0];
    p->t0 = pi_now_ms();
    p->timeout_ms = timeout_ms;
    p->deadline = p->t0 + timeout_ms;
    bash_cap_init(&p->cap);
    return true;
}

static void finish_bash_proc(BashProc *p, PiBashJob *job) {
    close(p->fd);
    p->fd = -1;
    int wstatus = 0;
    if (p->aborted || p->timed_out) {
        if (kill(-p->pid, SIGKILL) != 0 && errno == ESRCH) {
            (void)kill(p->pid, SIGKILL);
        }
        int64_t wait_end = pi_now_ms() + 1000;
        pid_t wr = 0;
        while (pi_now_ms() < wait_end) {
            wr = waitpid(p->pid, &wstatus, WNOHANG);
            if (wr != 0) break;
            struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
            (void)poll(&pf, 0, 20);
        }
        if (wr == 0) {
            (void)kill(p->pid, SIGKILL);
            (void)waitpid(p->pid, &wstatus, 0);
        }
    } else {
        (void)waitpid(p->pid, &wstatus, 0);
    }
    int exit_code = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1;
    job->is_error = false;
    job->result = format_bash_output(&p->cap, p->timed_out, p->aborted, exit_code, p->timeout_ms, &job->is_error);
    job->elapsed_ms = pi_now_ms() - p->t0;
}

void pi_tool_bash_batch(
    const char *cwd,
    PiBashJob *jobs,
    size_t count,
    volatile sig_atomic_t *abort_flag
) {
    if (!jobs || count == 0) return;

    char **cmds = (char **)calloc(count, sizeof(char *));
    int *timeouts = (int *)calloc(count, sizeof(int));
    bool *pending = (bool *)calloc(count, sizeof(bool));
    size_t remaining = 0;

    for (size_t i = 0; i < count; i++) {
        jobs[i].result = NULL;
        jobs[i].is_error = false;
        jobs[i].elapsed_ms = 0;
        char *err = NULL;
        if (!parse_bash_args(jobs[i].args_json, &cmds[i], &timeouts[i], &err)) {
            jobs[i].is_error = true;
            jobs[i].result = err;
        } else {
            pending[i] = true;
            remaining++;
        }
    }

    BashProc active[MAX_CONCURRENT_BASH];
    size_t active_count = 0;
    size_t next_idx = 0;
    char buf[8192];

    while (remaining > 0 || active_count > 0) {
        while (active_count < MAX_CONCURRENT_BASH && next_idx < count) {
            size_t ji = next_idx++;
            if (!pending[ji]) continue;
            pending[ji] = false;
            remaining--;
            if (abort_flag && *abort_flag) {
                jobs[ji].is_error = true;
                jobs[ji].result = pi_strdup("\n[aborted]");
                free(cmds[ji]);
                cmds[ji] = NULL;
                continue;
            }
            char *err = NULL;
            if (!spawn_bash_proc(cwd, ji, cmds[ji], timeouts[ji], &active[active_count], &err)) {
                jobs[ji].is_error = true;
                jobs[ji].result = err;
            } else {
                active_count++;
            }
            free(cmds[ji]);
            cmds[ji] = NULL;
        }

        if (active_count == 0) break;

        struct pollfd pfds[MAX_CONCURRENT_BASH];
        for (size_t i = 0; i < active_count; i++) {
            pfds[i].fd = active[i].fd;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }

        int pr = poll(pfds, (nfds_t)active_count, 20);
        pi_fire_poll_tick();
        if (pr < 0 && errno == EINTR) continue;

        int64_t now = pi_now_ms();
        bool global_abort = (abort_flag && *abort_flag);

        size_t i = 0;
        while (i < active_count) {
            bool done = false;
            if (global_abort) {
                active[i].aborted = true;
                done = true;
            } else if (now >= active[i].deadline) {
                active[i].timed_out = true;
                done = true;
            } else if (pr > 0 && (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                ssize_t n;
                bool eof = false;
                while ((n = read(active[i].fd, buf, sizeof(buf))) > 0) {
                    bash_cap_append(&active[i].cap, buf, (size_t)n);
                }
                if (n == 0) eof = true;
                if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
                if (eof) done = true;
            }

            if (done) {
                finish_bash_proc(&active[i], &jobs[active[i].job_idx]);
                active_count--;
                if (i < active_count) {
                    active[i] = active[active_count];
                    pfds[i] = pfds[active_count];
                }
            } else {
                i++;
            }
        }
    }

    for (size_t i = 0; i < count; i++) free(cmds[i]);
    free(cmds);
    free(timeouts);
    free(pending);
}

/* ---------- Background bash jobs + Noosfera auto-offload ---------- */
#define PI_MAX_BG_JOBS 16

typedef struct PiBgJob {
    bool used;
    char id[32];
    pid_t pid;
    char cwd[512];
    char *cmd;
    char log_path[128];
    char git_rev[32];
    int64_t started_ms;
    int64_t finished_ms;
    bool running;
    int exit_code;
    bool restored;
    bool detached_on_timeout;
    bool emit_events;
    bool notified_inline;
} PiBgJob;

static PiBgJob g_bg_jobs[PI_MAX_BG_JOBS];
static unsigned g_bg_seq = 0;

#define PI_MAX_BG_EVENTS 64
static PiBgJobEvent g_bg_events[PI_MAX_BG_EVENTS];
static uint64_t g_bg_event_seq = 0;

static void bg_emit_event(const char *kind, const PiBgJob *j) {
    if (!kind || !j) return;
    uint64_t seq = ++g_bg_event_seq;
    PiBgJobEvent *ev = &g_bg_events[(seq - 1) % PI_MAX_BG_EVENTS];
    memset(ev, 0, sizeof(*ev));
    ev->seq = seq;
    snprintf(ev->kind, sizeof(ev->kind), "%s", kind);
    snprintf(ev->job_id, sizeof(ev->job_id), "%s", j->id);
    snprintf(ev->workspace, sizeof(ev->workspace), "%s", j->cwd);
    snprintf(ev->log_path, sizeof(ev->log_path), "%s", j->log_path);
    ev->exit_code = j->exit_code;
    ev->running = j->running;
    ev->timestamp_ms = pi_now_ms();
}

uint64_t pi_bg_jobs_latest_seq(void) {
    return g_bg_event_seq;
}

static void bg_git_short_rev(const char *cwd, char *out, size_t cap) {
    out[0] = '\0';
    if (!cwd || !cwd[0] || cap < 2) return;
    StrBuf esc; sb_init(&esc);
    for (const char *s = cwd; *s; s++) {
        if (*s == '\'') sb_puts(&esc, "'\\''");
        else sb_putc(&esc, *s);
    }
    StrBuf cmd; sb_init(&cmd);
    sb_printf(&cmd, "git -C '%s' rev-parse --short HEAD </dev/null 2>/dev/null", esc.data);
    FILE *fp = popen(cmd.data, "r");
    sb_free(&cmd);
    sb_free(&esc);
    if (fp) {
        if (fgets(out, (int)cap, fp)) pi_trim_inplace(out);
        (void)pclose(fp);
    }
}

static bool bg_read_exit_sidecar(const char *log_path, int *exit_out) {
    if (!log_path || !log_path[0]) return false;
    char epath[160];
    snprintf(epath, sizeof(epath), "%s.exit", log_path);
    FILE *fp = fopen(epath, "r");
    if (!fp) return false;
    char buf[32] = {0};
    bool ok = (fgets(buf, sizeof(buf), fp) != NULL);
    fclose(fp);
    if (!ok) return false;
    pi_trim_inplace(buf);
    if (!buf[0]) return false;
    if (exit_out) *exit_out = atoi(buf);
    return true;
}

static void bg_refresh_job(PiBgJob *j) {
    if (!j || !j->used || !j->running || j->pid <= 0) return;
    if (j->restored) {
        if (kill(j->pid, 0) == 0 || errno == EPERM) return;
        j->running = false;
        j->finished_ms = pi_now_ms();
        int ec = -1;
        if (bg_read_exit_sidecar(j->log_path, &ec)) j->exit_code = ec;
        else j->exit_code = pi_file_exists(j->log_path) ? 0 : -1;
        if (j->emit_events && !j->notified_inline) bg_emit_event(j->exit_code == 0 ? "job.completed" : "job.failed", j);
        return;
    }
    int st = 0;
    pid_t wr = waitpid(j->pid, &st, WNOHANG);
    if (wr == j->pid) {
        j->running = false;
        j->finished_ms = pi_now_ms();
        j->exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (j->emit_events && !j->notified_inline) bg_emit_event(j->exit_code == 0 ? "job.completed" : "job.failed", j);
    } else if (wr < 0 && errno == ECHILD) {
        j->running = false;
        j->finished_ms = pi_now_ms();
        int ec = -1;
        if (bg_read_exit_sidecar(j->log_path, &ec)) j->exit_code = ec;
        else j->exit_code = -1;
        if (j->emit_events && !j->notified_inline) bg_emit_event(j->exit_code == 0 ? "job.completed" : "job.failed", j);
    }
}

size_t pi_bg_jobs_poll_events(uint64_t since_seq, PiBgJobEvent *out, size_t max_out, uint64_t *latest_seq_out) {
    for (int i = 0; i < PI_MAX_BG_JOBS; i++) {
        if (g_bg_jobs[i].used && g_bg_jobs[i].running) {
            bg_refresh_job(&g_bg_jobs[i]);
        }
    }
    if (latest_seq_out) *latest_seq_out = g_bg_event_seq;
    if (!out || max_out == 0 || g_bg_event_seq <= since_seq) return 0;

    uint64_t start_seq = since_seq + 1;
    if (g_bg_event_seq > PI_MAX_BG_EVENTS && start_seq < g_bg_event_seq - PI_MAX_BG_EVENTS + 1) {
        start_seq = g_bg_event_seq - PI_MAX_BG_EVENTS + 1;
    }
    size_t n = 0;
    for (uint64_t s = start_seq; s <= g_bg_event_seq && n < max_out; s++) {
        const PiBgJobEvent *ev = &g_bg_events[(s - 1) % PI_MAX_BG_EVENTS];
        if (ev->seq == s) {
            out[n++] = *ev;
        }
    }
    return n;
}

void pi_bg_jobs_cleanup(void) {
    for (int i = 0; i < PI_MAX_BG_JOBS; i++) {
        PiBgJob *j = &g_bg_jobs[i];
        if (!j->used) continue;
        if (!j->restored && j->running && j->pid > 0) {
            if (kill(-j->pid, SIGTERM) != 0 && errno == ESRCH) (void)kill(j->pid, SIGTERM);
            int64_t end = pi_now_ms() + 300;
            while (pi_now_ms() < end) {
                int st = 0;
                if (waitpid(j->pid, &st, WNOHANG) != 0) break;
                struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
                (void)poll(&pf, 0, 20);
            }
            if (kill(-j->pid, SIGKILL) != 0 && errno == ESRCH) (void)kill(j->pid, SIGKILL);
            int st = 0;
            (void)waitpid(j->pid, &st, WNOHANG);
        }
        free(j->cmd);
        memset(j, 0, sizeof(*j));
    }
}

size_t pi_bg_jobs_snapshot(PiBgJobSnapshot *out, size_t max_out) {
    if (!out || max_out == 0) return 0;
    size_t n = 0;
    for (int i = 0; i < PI_MAX_BG_JOBS && n < max_out; i++) {
        PiBgJob *j = &g_bg_jobs[i];
        if (!j->used) continue;
        bg_refresh_job(j);
        PiBgJobSnapshot *sn = &out[n++];
        memset(sn, 0, sizeof(*sn));
        snprintf(sn->id, sizeof(sn->id), "%s", j->id);
        sn->pid = (long)j->pid;
        snprintf(sn->cwd, sizeof(sn->cwd), "%s", j->cwd);
        snprintf(sn->cmd, sizeof(sn->cmd), "%s", j->cmd ? j->cmd : "");
        snprintf(sn->log_path, sizeof(sn->log_path), "%s", j->log_path);
        snprintf(sn->git_rev, sizeof(sn->git_rev), "%s", j->git_rev);
        sn->started_ms = j->started_ms;
        sn->exit_code = j->exit_code;
        sn->running = j->running;
    }
    return n;
}

void pi_bg_jobs_restore_one(
    const char *id,
    long pid,
    const char *cwd,
    const char *cmd,
    const char *log_path,
    const char *git_rev,
    int64_t started_ms,
    bool running,
    int exit_code
) {
    if (!id || !id[0]) return;
    int slot = -1;
    for (int i = 0; i < PI_MAX_BG_JOBS; i++) {
        if (g_bg_jobs[i].used && strcmp(g_bg_jobs[i].id, id) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < PI_MAX_BG_JOBS; i++) {
            if (!g_bg_jobs[i].used) { slot = i; break; }
        }
    }
    if (slot < 0) return;
    PiBgJob *j = &g_bg_jobs[slot];
    free(j->cmd);
    memset(j, 0, sizeof(*j));
    j->used = true;
    j->restored = true;
    snprintf(j->id, sizeof(j->id), "%s", id);
    j->pid = (pid_t)pid;
    snprintf(j->cwd, sizeof(j->cwd), "%s", cwd ? cwd : "");
    j->cmd = cmd ? pi_strdup(cmd) : NULL;
    snprintf(j->log_path, sizeof(j->log_path), "%s", log_path ? log_path : "");
    snprintf(j->git_rev, sizeof(j->git_rev), "%s", git_rev ? git_rev : "");
    j->started_ms = started_ms;
    j->running = running;
    j->exit_code = exit_code;
    bg_refresh_job(j);
}

static int bg_spawn_job_internal(
    const char *cwd,
    const char *cmd,
    bool detached_on_timeout,
    char *err_out,
    size_t err_cap
) {
    int slot = -1;
    for (int i = 0; i < PI_MAX_BG_JOBS; i++) {
        if (g_bg_jobs[i].used) bg_refresh_job(&g_bg_jobs[i]);
        if (!g_bg_jobs[i].used && slot < 0) slot = i;
    }
    if (slot < 0) {
        for (int i = 0; i < PI_MAX_BG_JOBS; i++) {
            if (!g_bg_jobs[i].running) {
                free(g_bg_jobs[i].cmd);
                memset(&g_bg_jobs[i], 0, sizeof(g_bg_jobs[i]));
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        if (err_out && err_cap > 0) snprintf(err_out, err_cap, "background job table full (16 max); kill or wait for existing jobs");
        return -1;
    }

    unsigned seq = ++g_bg_seq;
    char log_path[128];
    snprintf(log_path, sizeof(log_path), "/tmp/pi_bg_%ld_%u.log", (long)getpid(), seq);
    int lfd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (lfd < 0) {
        if (err_out && err_cap > 0) snprintf(err_out, err_cap, "failed to create background log %s", log_path);
        return -1;
    }
    fcntl(lfd, F_SETFD, FD_CLOEXEC);

    StrBuf wrapped; sb_init(&wrapped);
    sb_printf(&wrapped, "(\n%s\n)\nrc=$?\nprintf '%%d\\n' \"$rc\" > '%s.exit'\nexit \"$rc\"\n", cmd, log_path);

    pid_t pid = fork();
    if (pid < 0) {
        close(lfd);
        unlink(log_path);
        sb_free(&wrapped);
        if (err_out && err_cap > 0) snprintf(err_out, err_cap, "fork() failed for background bash job");
        return -1;
    }
    if (pid == 0) {
        if (setsid() < 0) (void)setpgid(0, 0);
        if (cwd && cwd[0]) { int cr = chdir(cwd); (void)cr; }
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        dup2(lfd, STDOUT_FILENO);
        dup2(lfd, STDERR_FILENO);
        close(lfd);
        execl("/bin/sh", "sh", "-c", wrapped.data, (char *)NULL);
        _exit(127);
    }
    close(lfd);
    sb_free(&wrapped);

    PiBgJob *j = &g_bg_jobs[slot];
    memset(j, 0, sizeof(*j));
    j->used = true;
    snprintf(j->id, sizeof(j->id), "bg_%u", seq);
    j->pid = pid;
    snprintf(j->cwd, sizeof(j->cwd), "%s", cwd ? cwd : "");
    j->cmd = pi_strdup(cmd);
    snprintf(j->log_path, sizeof(j->log_path), "%s", log_path);
    bg_git_short_rev(cwd, j->git_rev, sizeof(j->git_rev));
    j->started_ms = pi_now_ms();
    j->running = true;
    j->detached_on_timeout = detached_on_timeout;
    j->emit_events = !detached_on_timeout;
    if (j->emit_events) bg_emit_event("job.started", j);
    return slot;
}

static char *bg_spawn_job(const char *cwd, const char *cmd, bool *is_error) {
    char err[256] = {0};
    int slot = bg_spawn_job_internal(cwd, cmd, false, err, sizeof(err));
    if (slot < 0) {
        if (is_error) *is_error = true;
        return pi_strdup(err[0] ? err : "failed to spawn background job");
    }
    PiBgJob *j = &g_bg_jobs[slot];
    StrBuf out;
    sb_init(&out);
    sb_printf(&out, "{\"job_id\":\"%s\",\"pid\":%ld,\"status\":\"running\",\"cwd\":",
        j->id, (long)j->pid);
    json_write_escaped(&out, j->cwd);
    if (j->git_rev[0]) {
        sb_puts(&out, ",\"rev\":");
        json_write_escaped(&out, j->git_rev);
    }
    sb_puts(&out, ",\"log_path\":");
    json_write_escaped(&out, j->log_path);
    sb_putc(&out, '}');
    return sb_take(&out);
}

static char *read_file_tail_lines(const char *path, int tail_lines) {
    FILE *fp = fopen(path, "r");
    if (!fp) return pi_strdup("(log unavailable)");
    size_t cap = 65536;
    char *buf = (char *)malloc(cap + 1);
    if (!buf) { fclose(fp); return pi_strdup(""); }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    if (sz > (long)cap) fseek(fp, -(long)cap, SEEK_END);
    else fseek(fp, 0, SEEK_SET);
    size_t n = fread(buf, 1, cap, fp);
    fclose(fp);
    buf[n] = '\0';
    if (tail_lines < 1) tail_lines = 50;
    if (tail_lines > 500) tail_lines = 500;
    int lines = 0;
    size_t pos = n;
    while (pos > 0) {
        pos--;
        if (buf[pos] == '\n' && pos + 1 < n) {
            lines++;
            if (lines >= tail_lines) {
                char *ret = pi_strdup(buf + pos + 1);
                free(buf);
                return ret;
            }
        }
    }
    return buf;
}

char *pi_tool_bash_status(const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *a = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    const char *jid = json_get_str(a, "job_id", NULL);
    int tail = (int)json_get_num(a, "tail_lines", 50);
    char *jid_copy = (jid && jid[0]) ? pi_strdup(jid) : NULL;
    json_free(a);

    if (!jid_copy) {
        StrBuf sb; sb_init(&sb);
        int found = 0;
        for (int i = 0; i < PI_MAX_BG_JOBS; i++) {
            PiBgJob *j = &g_bg_jobs[i];
            if (!j->used) continue;
            bg_refresh_job(j);
            int64_t end = j->running ? pi_now_ms() : j->finished_ms;
            sb_printf(&sb, "%s  status=%s  pid=%ld  elapsed=%.1fs",
                j->id, j->running ? "running" : "exited", (long)j->pid,
                (double)(end - j->started_ms) / 1000.0);
            if (!j->running) sb_printf(&sb, "  exit=%d", j->exit_code);
            if (j->cwd[0]) sb_printf(&sb, "  cwd=%s", j->cwd);
            if (j->git_rev[0]) sb_printf(&sb, "  rev=%s", j->git_rev);
            sb_printf(&sb, "  log=%s  cmd=%s\n", j->log_path, j->cmd ? j->cmd : "");
            found++;
        }
        if (found == 0) sb_puts(&sb, "(no background jobs)");
        return sb_take(&sb);
    }

    for (int i = 0; i < PI_MAX_BG_JOBS; i++) {
        PiBgJob *j = &g_bg_jobs[i];
        if (!j->used || strcmp(j->id, jid_copy) != 0) continue;
        free(jid_copy);
        bg_refresh_job(j);
        int64_t end = j->running ? pi_now_ms() : j->finished_ms;
        char *tail_txt = read_file_tail_lines(j->log_path, tail);
        StrBuf sb; sb_init(&sb);
        sb_printf(&sb, "job_id=%s status=%s pid=%ld elapsed=%.1fs",
            j->id, j->running ? "running" : "exited", (long)j->pid,
            (double)(end - j->started_ms) / 1000.0);
        if (!j->running) sb_printf(&sb, " exit=%d", j->exit_code);
        if (j->cwd[0]) sb_printf(&sb, " cwd=%s", j->cwd);
        if (j->git_rev[0]) sb_printf(&sb, " rev=%s", j->git_rev);
        sb_printf(&sb, " log=%s\n%s", j->log_path, tail_txt ? tail_txt : "");
        free(tail_txt);
        return sb_take(&sb);
    }

    if (is_error) *is_error = true;
    char *msg = err_str("background job '%s' not found", jid_copy);
    free(jid_copy);
    return msg;
}

char *pi_tool_bash_kill(const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *a = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    const char *jid = json_get_str(a, "job_id", NULL);
    if (!jid || !jid[0]) {
        json_free(a);
        if (is_error) *is_error = true;
        return pi_strdup("bash_kill requires 'job_id'");
    }
    char *jid_copy = pi_strdup(jid);
    json_free(a);

    for (int i = 0; i < PI_MAX_BG_JOBS; i++) {
        PiBgJob *j = &g_bg_jobs[i];
        if (!j->used || strcmp(j->id, jid_copy) != 0) continue;
        free(jid_copy);
        bg_refresh_job(j);
        if (!j->running) {
            StrBuf mb; sb_init(&mb);
            sb_printf(&mb, "job %s already exited (exit=%d)", j->id, j->exit_code);
            return sb_take(&mb);
        }
        if (kill(-j->pid, SIGTERM) != 0 && errno == ESRCH) (void)kill(j->pid, SIGTERM);
        int64_t end = pi_now_ms() + 800;
        while (pi_now_ms() < end) {
            bg_refresh_job(j);
            if (!j->running) break;
            struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
            (void)poll(&pf, 0, 25);
        }
        if (j->running) {
            if (kill(-j->pid, SIGKILL) != 0 && errno == ESRCH) (void)kill(j->pid, SIGKILL);
            int st = 0;
            (void)waitpid(j->pid, &st, 0);
            j->running = false;
            j->finished_ms = pi_now_ms();
            j->exit_code = -15;
            if (j->emit_events && !j->notified_inline) bg_emit_event("job.cancelled", j);
        } else {
            j->exit_code = -15;
            if (j->emit_events && !j->notified_inline) bg_emit_event("job.cancelled", j);
        }
        {
            StrBuf mb; sb_init(&mb);
            sb_printf(&mb, "killed job %s (pid=%ld)", j->id, (long)j->pid);
            return sb_take(&mb);
        }
    }

    if (is_error) *is_error = true;
    char *msg = err_str("background job '%s' not found", jid_copy);
    free(jid_copy);
    return msg;
}

bool pi_tool_should_offload_cmd(const char *cmd) {
    if (!cmd || !cmd[0]) return false;
    if (pi_icontains(cmd, "nc.ts") || pi_icontains(cmd, "noosfera")) return false;
    static const char *const kHeavy[] = {
        "cargo build", "cargo test", "cargo check", "cargo clippy",
        "bun test", "bun run build", "bun run test",
        "pnpm build", "pnpm test", "pnpm run build", "pnpm run test",
        "npm run build", "npm test", "vitest", "jest", "pytest",
        "vite build", "next build", "tsc ", "eslint", "biome ", "ruff ",
        "playwright", "make test", "make test-san", "make check-clang", NULL
    };
    for (int i = 0; kHeavy[i]; i++) {
        if (pi_icontains(cmd, kHeavy[i])) return true;
    }
    return false;
}

static char *build_offload_args_json(const char *cwd, const char *cmd, int timeout_ms, char *tpl_out, size_t tpl_cap, bool *is_error) {
    char *home = pi_home_dir();
    char *nc_path = pi_path_join(home, ".gemini/config/skills/noosfera-cloud/scripts/nc.ts");
    free(home);
    if (!pi_file_exists(nc_path)) {
        free(nc_path);
        if (is_error) *is_error = true;
        return NULL;
    }
    const char *tpl = pi_icontains(cmd, "playwright") ? "athena-qa" : "coding";
    snprintf(tpl_out, tpl_cap, "%s", tpl);
    int timeout_s = timeout_ms > 0 ? (timeout_ms / 1000) : 180;
    if (timeout_s < 30) timeout_s = 30;
    if (timeout_s > 600) timeout_s = 600;

    StrBuf esc_cmd; sb_init(&esc_cmd);
    for (const char *s = cmd; *s; s++) {
        if (*s == '\'') sb_puts(&esc_cmd, "'\\''");
        else sb_putc(&esc_cmd, *s);
    }
    StrBuf wrap; sb_init(&wrap);
    sb_printf(&wrap, "bun \"%s\" run --template %s --sync \"%s\" --remote-dir /workspace/work --timeout %d -- bash -lc 'cd /workspace/work && %s'",
        nc_path, tpl, cwd ? cwd : ".", timeout_s, esc_cmd.data);
    free(nc_path);
    sb_free(&esc_cmd);

    StrBuf aj; sb_init(&aj);
    sb_puts(&aj, "{\"command\":");
    json_write_escaped(&aj, wrap.data);
    sb_printf(&aj, ",\"timeout_ms\":%d}", (timeout_s + 60) * 1000);
    sb_free(&wrap);
    return sb_take(&aj);
}

char *pi_tool_bash_ex(const char *cwd, const char *args_json, const char *offload_mode, volatile sig_atomic_t *abort_flag, bool *is_error) {
    char *cmd = NULL;
    int timeout_ms = 30000;
    char *perr = NULL;
    if (!parse_bash_args(args_json, &cmd, &timeout_ms, &perr)) {
        if (is_error) *is_error = true;
        return perr ? perr : pi_strdup("invalid bash arguments");
    }
    char jerr[64];
    JsonVal *av = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    bool bg = av ? json_get_bool(av, "background", false) : false;
    bool keep_alive = av ? json_get_bool(av, "keep_alive_on_timeout", false) : false;
    bool has_timeout = av && json_obj_get(av, "timeout_ms") != NULL;
    json_free(av);

    if (bg) {
        char *res = bg_spawn_job(cwd, cmd, is_error);
        free(cmd);
        return res;
    }

    if (pi_tool_should_offload_cmd(cmd) && !has_timeout) {
        timeout_ms = 120000;
    }

    if (offload_mode && strcmp(offload_mode, "noosfera") == 0 && pi_tool_should_offload_cmd(cmd)) {
        char tpl[32] = {0};
        char *oargs = build_offload_args_json(cwd, cmd, timeout_ms, tpl, sizeof(tpl), is_error);
        free(cmd);
        if (!oargs) {
            return pi_strdup("error: --offload noosfera requested but ~/.gemini/config/skills/noosfera-cloud/scripts/nc.ts was not found");
        }
        PiBashJob job = { .args_json = oargs, .result = NULL, .is_error = false, .elapsed_ms = 0 };
        pi_tool_bash_batch(cwd, &job, 1, abort_flag);
        free(oargs);
        if (is_error) *is_error = job.is_error;
        StrBuf out; sb_init(&out);
        sb_printf(&out, "[offloaded -> Noosfera Cloud (%s)]\n%s", tpl, job.result ? job.result : "(no output)");
        free(job.result);
        return sb_take(&out);
    }

    if (keep_alive || pi_tool_should_offload_cmd(cmd)) {
        char err[256] = {0};
        int slot = bg_spawn_job_internal(cwd, cmd, true, err, sizeof(err));
        free(cmd);
        if (slot < 0) {
            if (is_error) *is_error = true;
            return pi_strdup(err[0] ? err : "failed to spawn background job");
        }
        PiBgJob *j = &g_bg_jobs[slot];
        int64_t deadline = pi_now_ms() + timeout_ms;
        while (pi_now_ms() < deadline) {
            if (abort_flag && *abort_flag) {
                if (kill(-j->pid, SIGTERM) != 0 && errno == ESRCH) (void)kill(j->pid, SIGTERM);
                int64_t ke = pi_now_ms() + 300;
                while (pi_now_ms() < ke) {
                    bg_refresh_job(j);
                    if (!j->running) break;
                    struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
                    (void)poll(&pf, 0, 20);
                }
                if (j->running) {
                    if (kill(-j->pid, SIGKILL) != 0 && errno == ESRCH) (void)kill(j->pid, SIGKILL);
                    int st = 0; (void)waitpid(j->pid, &st, WNOHANG);
                }
                char epath[160];
                snprintf(epath, sizeof(epath), "%s.exit", j->log_path);
                unlink(epath);
                unlink(j->log_path);
                free(j->cmd);
                memset(j, 0, sizeof(*j));
                if (is_error) *is_error = true;
                return pi_strdup("[aborted]");
            }
            bg_refresh_job(j);
            if (!j->running) break;
            struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
            (void)poll(&pf, 0, 25);
        }
        bg_refresh_job(j);
        if (!j->running) {
            j->notified_inline = true;
            j->emit_events = false;
            char *txt = pi_read_file(j->log_path, NULL);
            int ec = j->exit_code;
            char epath[160];
            snprintf(epath, sizeof(epath), "%s.exit", j->log_path);
            unlink(epath);
            unlink(j->log_path);
            free(j->cmd);
            memset(j, 0, sizeof(*j));
            if (is_error) *is_error = (ec != 0);
            if (!txt || !txt[0]) {
                free(txt);
                StrBuf eb; sb_init(&eb);
                sb_printf(&eb, "(no output, exit=%d)", ec);
                return sb_take(&eb);
            }
            if (ec != 0) {
                StrBuf ob; sb_init(&ob);
                sb_puts(&ob, txt);
                sb_printf(&ob, "\n[exit %d]", ec);
                free(txt);
                return sb_take(&ob);
            }
            return txt;
        }
        /* Still running after timeout_ms: detach without killing */
        j->notified_inline = false;
        j->emit_events = true;
        bg_emit_event("job.started", j);
        if (is_error) *is_error = false;
        char *tail = read_file_tail_lines(j->log_path, 40);
        StrBuf out; sb_init(&out);
        sb_printf(&out,
            "[still running — detached after %d ms (NOT killed, NOT a crash)]\n"
            "job_id=%s pid=%ld cwd=%s%s%s log=%s\n"
            "Use bash_status {\"job_id\":\"%s\"} to poll progress or bash_kill {\"job_id\":\"%s\"} to stop. Do NOT start a duplicate build/test.\n"
            "--- recent output ---\n%s",
            timeout_ms, j->id, (long)j->pid, j->cwd,
            j->git_rev[0] ? " rev=" : "", j->git_rev[0] ? j->git_rev : "",
            j->log_path, j->id, j->id, tail ? tail : "");
        free(tail);
        return sb_take(&out);
    }

    free(cmd);
    PiBashJob job = { .args_json = args_json, .result = NULL, .is_error = false, .elapsed_ms = 0 };
    pi_tool_bash_batch(cwd, &job, 1, abort_flag);
    if (is_error) *is_error = job.is_error;
    return job.result ? job.result : pi_strdup("(no output)");
}

char *pi_tool_bash(const char *cwd, const char *args_json, volatile sig_atomic_t *abort_flag, bool *is_error) {
    return pi_tool_bash_ex(cwd, args_json, NULL, abort_flag, is_error);
}

/* ---------- parallel read-only batch (pthread pool) ---------- */
/* pi_tool_read / pi_tool_grep / pi_tool_find / pi_tool_ls hold no shared
 * mutable static state: every buffer, cursor and accumulator they use is
 * stack- or heap-local, and the only static data in this translation unit is
 * the read-only kBuiltinTools table. They are therefore safe to run
 * concurrently, each on its own job slot. */

#define MAX_CONCURRENT_READONLY 16

typedef struct ReadonlyPool {
    const char *cwd;
    PiReadonlyJob *jobs;
    size_t count;
    size_t next_idx;
    pthread_mutex_t mu;
} ReadonlyPool;

static char *readonly_exec_one(const char *cwd, const char *tool_name, const char *args_json, bool *is_error) {
    if (!tool_name) {
        if (is_error) *is_error = true;
        return pi_strdup("missing tool name");
    }
    if (strcmp(tool_name, "read") == 0) return pi_tool_read(cwd, args_json, is_error);
    if (strcmp(tool_name, "grep") == 0) return pi_tool_grep(cwd, args_json, is_error);
    if (strcmp(tool_name, "find") == 0) return pi_tool_find(cwd, args_json, is_error);
    if (strcmp(tool_name, "ls") == 0) return pi_tool_ls(cwd, args_json, is_error);
    if (is_error) *is_error = true;
    return err_str("tool '%s' is not a read-only tool", tool_name);
}

static void readonly_pool_run(ReadonlyPool *pool) {
    for (;;) {
        pthread_mutex_lock(&pool->mu);
        size_t idx = pool->next_idx;
        if (idx < pool->count) pool->next_idx = idx + 1;
        pthread_mutex_unlock(&pool->mu);
        if (idx >= pool->count) break;

        PiReadonlyJob *job = &pool->jobs[idx];
        int64_t t0 = pi_now_ms();
        bool is_err = false;
        char *res = readonly_exec_one(pool->cwd, job->tool_name, job->args_json, &is_err);
        job->elapsed_ms = pi_now_ms() - t0;
        job->is_error = is_err;
        job->result = res ? res : pi_strdup("(no output)");
    }
}

static void *readonly_worker(void *arg) {
    readonly_pool_run((ReadonlyPool *)arg);
    return NULL;
}

void pi_tool_readonly_batch(const char *cwd, PiReadonlyJob *jobs, size_t count) {
    if (!jobs || count == 0) return;

    for (size_t i = 0; i < count; i++) {
        jobs[i].result = NULL;
        jobs[i].is_error = false;
        jobs[i].elapsed_ms = 0;
    }

    ReadonlyPool pool;
    pool.cwd = cwd;
    pool.jobs = jobs;
    pool.count = count;
    pool.next_idx = 0;

    /* Tiny batches are not worth the thread setup cost. */
    if (count <= 1) {
        readonly_pool_run(&pool);
        return;
    }

    if (pthread_mutex_init(&pool.mu, NULL) != 0) {
        readonly_pool_run(&pool);
        return;
    }

    /* The creating thread also works the queue, so N-1 extra threads gives
     * min(count, 16) total workers. */
    size_t n_workers = count < MAX_CONCURRENT_READONLY ? count : MAX_CONCURRENT_READONLY;
    size_t extra_threads = n_workers > 0 ? n_workers - 1 : 0;
    pthread_t threads[MAX_CONCURRENT_READONLY];
    size_t started = 0;
    for (size_t i = 0; i < extra_threads; i++) {
        if (pthread_create(&threads[started], NULL, readonly_worker, &pool) != 0) break;
        started++;
    }

    if (started == 0) {
        /* Thread creation unavailable: fall back to inline execution. */
        readonly_pool_run(&pool);
    } else {
        /* The creating thread joins the pool so no worker sits idle. */
        readonly_pool_run(&pool);
        for (size_t i = 0; i < started; i++) {
            (void)pthread_join(threads[i], NULL);
        }
    }

    pthread_mutex_destroy(&pool.mu);
}

/* ---------- grep ---------- */
#define PI_MAX_WALK_DEPTH 32

static void grep_walk(const char *root, const char *dir, const char *pattern, const char *glob, StrBuf *out, int *matches, int max_matches, int depth) {
    if (*matches >= max_matches || depth >= PI_MAX_WALK_DEPTH) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *matches < max_matches) {
        if (should_skip_dir(ent->d_name)) continue;
        char *full = pi_path_join(dir, ent->d_name);
        struct stat st;
        if (lstat(full, &st) != 0) { free(full); continue; }
        if (S_ISDIR(st.st_mode)) {
            grep_walk(root, full, pattern, glob, out, matches, max_matches, depth + 1);
        } else if (S_ISREG(st.st_mode) && st.st_size <= 2 * 1024 * 1024) {
            if (glob && glob[0] && !pi_glob_match(glob, ent->d_name)) {
                free(full);
                continue;
            }
            size_t len = 0;
            char *txt = pi_read_file(full, &len);
            if (txt && !is_binary_buf(txt, len)) {
                const char *rel = full;
                size_t rl = strlen(root);
                if (pi_starts_with(full, root) && full[rl] == '/') rel = full + rl + 1;
                int line_no = 1;
                size_t i = 0;
                while (i < len && *matches < max_matches) {
                    size_t start = i;
                    while (i < len && txt[i] != '\n') i++;
                    char *line = pi_strndup(txt + start, i - start);
                    if (i < len && txt[i] == '\n') i++;
                    if (line && pi_icontains(line, pattern)) {
                        if (strlen(line) > 220) line[220] = '\0';
                        sb_printf(out, "%s:%d:%s\n", rel, line_no, line);
                        (*matches)++;
                    }
                    free(line);
                    line_no++;
                }
            }
            free(txt);
        }
        free(full);
    }
    closedir(d);
}

char *pi_tool_grep(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *pattern = json_get_str(args, "pattern", NULL);
    const char *path = json_get_str(args, "path", ".");
    const char *glob = json_get_str(args, "glob", NULL);
    if (!pattern || !pattern[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameter 'pattern'");
    }
    char *root = pi_path_resolve(cwd, path);
    StrBuf out;
    sb_init(&out);
    int matches = 0;
    grep_walk(root, root, pattern, glob, &out, &matches, 200, 0);
    if (matches == 0) sb_puts(&out, "(no matches)");
    else if (matches >= 200) sb_puts(&out, "... (capped at 200 matches)\n");
    free(root);
    json_free(args);
    return sb_take(&out);
}

/* ---------- find ---------- */
static void find_walk(const char *root, const char *dir, const char *pattern, StrBuf *out, int *found, int max_found, int depth) {
    if (*found >= max_found || depth >= PI_MAX_WALK_DEPTH) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *found < max_found) {
        if (should_skip_dir(ent->d_name)) continue;
        char *full = pi_path_join(dir, ent->d_name);
        struct stat st;
        if (lstat(full, &st) != 0) { free(full); continue; }
        const char *rel = full;
        size_t rl = strlen(root);
        if (pi_starts_with(full, root) && full[rl] == '/') rel = full + rl + 1;
        if (S_ISDIR(st.st_mode)) {
            find_walk(root, full, pattern, out, found, max_found, depth + 1);
        } else {
            bool match = !pattern || !pattern[0] ||
                         pi_glob_match(pattern, ent->d_name) ||
                         pi_icontains(rel, pattern);
            if (match) {
                sb_printf(out, "%s\n", rel);
                (*found)++;
            }
        }
        free(full);
    }
    closedir(d);
}

char *pi_tool_find(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *pattern = json_get_str(args, "pattern", "");
    const char *path = json_get_str(args, "path", ".");
    char *root = pi_path_resolve(cwd, path);
    StrBuf out;
    sb_init(&out);
    int found = 0;
    find_walk(root, root, pattern, &out, &found, 300, 0);
    if (found == 0) sb_puts(&out, "(no matching files)");
    else if (found >= 300) sb_puts(&out, "... (capped at 300 files)\n");
    free(root);
    json_free(args);
    return sb_take(&out);
}

/* ---------- ls ---------- */
static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

char *pi_tool_ls(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *path = json_get_str(args, "path", ".");
    char *dir = pi_path_resolve(cwd, path);
    json_free(args);

    DIR *d = opendir(dir);
    if (!d) {
        char *r = err_str("cannot open directory '%s'", dir);
        free(dir);
        if (is_error) *is_error = true;
        return r;
    }

    char **names = NULL;
    size_t count = 0, cap = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 32;
            char **nn = (char **)realloc(names, ncap * sizeof(char *));
            if (!nn) break;
            names = nn;
            cap = ncap;
        }
        names[count++] = pi_strdup(ent->d_name);
    }
    closedir(d);

    if (count > 1) qsort(names, count, sizeof(char *), cmp_str_ptr);

    StrBuf out;
    sb_init(&out);
    for (size_t i = 0; i < count; i++) {
        char *full = pi_path_join(dir, names[i]);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            sb_printf(&out, "%s/\n", names[i]);
        } else if (stat(full, &st) == 0) {
            if (st.st_size >= 1024 * 1024)
                sb_printf(&out, "%s (%.1f MB)\n", names[i], (double)st.st_size / (1024.0 * 1024.0));
            else if (st.st_size >= 1024)
                sb_printf(&out, "%s (%.1f KB)\n", names[i], (double)st.st_size / 1024.0);
            else
                sb_printf(&out, "%s (%lld B)\n", names[i], (long long)st.st_size);
        } else {
            sb_printf(&out, "%s\n", names[i]);
        }
        free(full);
        free(names[i]);
    }
    free(names);
    free(dir);
    if (out.len == 0) sb_puts(&out, "(empty directory)");
    return sb_take(&out);
}

/* ---------- Registry ---------- */
static const PiToolDef kBuiltinTools[] = {
    {
        "read",
        "Read a text file with 1-indexed line numbers, or an image file (PNG/JPEG/WebP/GIF <= 5 MB; supports optional crop/max_dim) for vision models.",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path to file\"},\"offset\":{\"type\":\"integer\",\"description\":\"1-indexed start line\"},\"limit\":{\"type\":\"integer\",\"description\":\"Max lines to read\"},\"crop\":{\"type\":\"array\",\"description\":\"Optional [x, y, w, h] pixel crop rectangle for image files\",\"items\":{\"type\":\"integer\"}},\"max_dim\":{\"type\":\"integer\",\"description\":\"Optional max width/height in pixels to downscale image files\"},\"refresh\":{\"type\":\"boolean\",\"description\":\"Bypass duplicate-read cache\"}},\"required\":[\"path\"]}"
    },
    {
        "write",
        "Create or overwrite a file, creating parent directories if needed.",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path to file\"},\"content\":{\"type\":\"string\",\"description\":\"Full file content\"}},\"required\":[\"path\",\"content\"]}"
    },
    {
        "edit",
        "Replace exact unique substring(s) in a file (single old_text/new_text or 'edits' array).",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path to file\"},\"old_text\":{\"type\":\"string\",\"description\":\"Exact unique text to replace\"},\"new_text\":{\"type\":\"string\",\"description\":\"Replacement text\"},\"auto_diagnostics\":{\"type\":\"boolean\",\"description\":\"Run lsp_diagnostics on edited file and append inline\"},\"check\":{\"type\":\"boolean\",\"description\":\"Alias for auto_diagnostics\"},\"edits\":{\"type\":\"array\",\"description\":\"Batch of {oldText,newText} edits applied sequentially\",\"items\":{\"type\":\"object\",\"properties\":{\"oldText\":{\"type\":\"string\"},\"newText\":{\"type\":\"string\"},\"old_text\":{\"type\":\"string\"},\"new_text\":{\"type\":\"string\"}}}}},\"required\":[\"path\"]}"
    },
    {
        "bash",
        "Execute a shell command in the working directory and capture stdout/stderr. Pass background:true for long builds/tests, then poll with bash_status or stop with bash_kill.",
        "{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\",\"description\":\"Shell command to run\"},\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Timeout in ms (default 30000)\"},\"background\":{\"type\":\"boolean\",\"description\":\"Run detached in background and return job_id immediately\"},\"keep_alive_on_timeout\":{\"type\":\"boolean\",\"description\":\"Detach instead of killing if timeout_ms is reached\"},\"refresh\":{\"type\":\"boolean\",\"description\":\"Bypass duplicate inspection cache\"}},\"required\":[\"command\"]}"
    },
    {
        "bash_status",
        "Check status and tail log output of background bash jobs started with background:true.",
        "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\",\"description\":\"Optional job_id (omit to list all jobs)\"},\"tail_lines\":{\"type\":\"integer\",\"description\":\"Number of trailing log lines to return (default 50)\"}}}"
    },
    {
        "bash_kill",
        "Terminate a running background bash job by job_id.",
        "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\",\"description\":\"Background job_id to stop\"}},\"required\":[\"job_id\"]}"
    },
    {
        "grep",
        "Search files recursively for a case-insensitive substring.",
        "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\",\"description\":\"Substring to search for\"},\"path\":{\"type\":\"string\",\"description\":\"Directory to search\"},\"glob\":{\"type\":\"string\",\"description\":\"Optional filename glob filter\"},\"refresh\":{\"type\":\"boolean\",\"description\":\"Bypass duplicate-read cache\"}},\"required\":[\"pattern\"]}"
    },
    {
        "find",
        "Find files recursively by glob or substring.",
        "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\",\"description\":\"Glob or substring\"},\"path\":{\"type\":\"string\",\"description\":\"Directory to search\"},\"refresh\":{\"type\":\"boolean\",\"description\":\"Bypass duplicate-read cache\"}}}"
    },
    {
        "ls",
        "List directory contents sorted alphabetically.",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Directory to list\"},\"refresh\":{\"type\":\"boolean\",\"description\":\"Bypass duplicate-read cache\"}}}"
    },
    {
        "codemode",
        "Run JavaScript in a sandboxed QuickJS-ng VM with async tools.<name>(args), console.log(), store(k,v), load(k), api().",
        "{\"type\":\"object\",\"properties\":{\"code\":{\"type\":\"string\",\"description\":\"JavaScript async function body\"},\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Timeout in ms (default 30000)\"}},\"required\":[\"code\"]}"
    },
    {
        "subagent",
        "Delegate a task (or parallel 'tasks' array) to isolated child agent(s) with fresh context.",
        "{\"type\":\"object\",\"properties\":{\"task\":{\"type\":\"string\",\"description\":\"Task for a single subagent\"},\"role\":{\"type\":\"string\",\"description\":\"Optional label\"},\"provider\":{\"type\":\"string\",\"description\":\"Optional provider override (e.g. fireworks-ai)\"},\"model\":{\"type\":\"string\",\"description\":\"Optional model override (provider/model or alias, e.g. fireworks/fw-deepseek-ultrafast, nexus)\"},\"thinking\":{\"type\":\"string\",\"description\":\"Optional thinking level (off|minimal|low|medium|high|xhigh; defaults to off for ultrafast models)\"},\"tools\":{\"type\":\"string\",\"description\":\"Optional tool scope: readonly (read,grep,find,ls), all, or comma list (default: core 7 tools; tasks with write_paths default to read,edit,write,grep,find,ls)\"},\"write_paths\":{\"type\":\"array\",\"description\":\"Optional per-task list of paths this worker may write (enforced via PI_WRITE_SCOPE). Must be disjoint across tasks in a batch; defaults tools to read,edit,write,grep,find,ls (no bash)\",\"items\":{\"type\":\"string\"}},\"preload_files\":{\"type\":\"array\",\"description\":\"Optional files/line ranges pre-injected before turn 1 (string path or {path,offset,limit})\",\"items\":{}},\"context_symbols\":{\"type\":\"array\",\"description\":\"Optional symbol names resolved via LSP/local index and pre-injected before turn 1\",\"items\":{\"type\":\"string\"}},\"verify_cmd\":{\"type\":\"string\",\"description\":\"Optional compile/test command run after worker finishes; failures feed back to worker for up to verify_retries internal fixes (0 coordinator turns)\"},\"verify_retries\":{\"type\":\"integer\",\"description\":\"Max internal compile/verify retries (0..3, default 2)\"},\"batch_verify_cmd\":{\"type\":\"string\",\"description\":\"Optional compile/test command run ONCE after all parallel batch workers finish; parses compiler errors, routes failing files back only to owning write_paths workers, and retries up to batch_verify_retries times (0 coordinator turns)\"},\"batch_verify_retries\":{\"type\":\"integer\",\"description\":\"Max batch_verify_cmd auto-fix rounds (0..2, default 1)\"},\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Optional total worker timeout in ms (reserves grace window for wrap-up and writes salvage report)\"},\"concurrency\":{\"type\":\"integer\",\"description\":\"Max concurrent workers (1..128, default 8 or PI_SUBAGENT_CONCURRENCY; auto-throttles on 429)\"},\"topology\":{\"type\":\"string\",\"description\":\"Batch topology: flat (default; every task runs independently) or map_reduce (run the tasks as map workers, then fold their outputs into one final answer with reduce_prompt)\"},\"squad_size\":{\"type\":\"integer\",\"description\":\"Size of the worker squad for map_reduce (2..64, default 16)\"},\"reduce_prompt\":{\"type\":\"string\",\"description\":\"Instruction for the map_reduce reducer that folds worker outputs into the final answer (default: a concise synthesis)\"},\"reduce_model\":{\"type\":\"string\",\"description\":\"Optional model override for the reducer (provider/model or alias); defaults to the batch model\"},\"reduce_provider\":{\"type\":\"string\",\"description\":\"Optional provider override for the reducer (e.g. fireworks-ai); defaults to the batch provider\"},\"max_output_chars\":{\"type\":\"integer\",\"description\":\"Per-worker inline output cap (default: auto-scaled 65536/n clamped 512..4096 when >8 tasks; full output is spilled to a private /tmp dir)\"},\"max_turns\":{\"type\":\"integer\",\"description\":\"Max turns (default 15, max 30)\"},\"tasks\":{\"type\":\"array\",\"description\":\"Run up to 512 subagents via adaptive sliding pool\",\"items\":{\"type\":\"object\",\"properties\":{\"task\":{\"type\":\"string\"},\"role\":{\"type\":\"string\"},\"provider\":{\"type\":\"string\"},\"model\":{\"type\":\"string\"},\"thinking\":{\"type\":\"string\"},\"tools\":{\"type\":\"string\"},\"write_paths\":{\"type\":\"array\",\"description\":\"Paths this task may write; must not overlap other tasks' write_paths\",\"items\":{\"type\":\"string\"}},\"preload_files\":{\"type\":\"array\",\"items\":{}},\"context_symbols\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"verify_cmd\":{\"type\":\"string\"},\"verify_retries\":{\"type\":\"integer\"},\"timeout_ms\":{\"type\":\"integer\"},\"max_turns\":{\"type\":\"integer\"}},\"required\":[\"task\"]}}}}"
    }
};

PiToolDef *pi_tools_build_defs(const PiExtRuntime *rt, size_t *out_count) {
    size_t bn = sizeof(kBuiltinTools) / sizeof(kBuiltinTools[0]);
    size_t en = rt ? rt->tool_count : 0;
    size_t total = bn + en;
    PiToolDef *defs = (PiToolDef *)calloc(total, sizeof(PiToolDef));
    if (!defs) { if (out_count) *out_count = 0; return NULL; }
    for (size_t i = 0; i < bn; i++) defs[i] = kBuiltinTools[i];
    for (size_t i = 0; i < en; i++) {
        defs[bn + i].name = rt->tools[i].name;
        defs[bn + i].description = rt->tools[i].description;
        defs[bn + i].parameters_json_schema = rt->tools[i].parameters_json_schema;
    }
    if (out_count) *out_count = total;
    return defs;
}

void pi_tools_free_defs(PiToolDef *defs) {
    free(defs);
}

char *pi_tools_execute(
    const char *cwd,
    const PiExtRuntime *rt,
    const char *tool_name,
    const char *args_json,
    volatile sig_atomic_t *abort_flag,
    bool *is_error_out
) {
    if (!tool_name) {
        if (is_error_out) *is_error_out = true;
        return pi_strdup("missing tool name");
    }
    if (strcmp(tool_name, "read") == 0) return pi_tool_read(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "write") == 0) return pi_tool_write(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "edit") == 0) return pi_tool_edit(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "bash") == 0) return pi_tool_bash(cwd, args_json, abort_flag, is_error_out);
    if (strcmp(tool_name, "bash_status") == 0) return pi_tool_bash_status(args_json, is_error_out);
    if (strcmp(tool_name, "bash_kill") == 0) return pi_tool_bash_kill(args_json, is_error_out);
    if (strcmp(tool_name, "grep") == 0) return pi_tool_grep(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "find") == 0) return pi_tool_find(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "ls") == 0) return pi_tool_ls(cwd, args_json, is_error_out);

    if (rt) {
        for (size_t i = 0; i < rt->tool_count; i++) {
            if (rt->tools[i].name && strcmp(rt->tools[i].name, tool_name) == 0) {
                char *res = rt->tools[i].execute(args_json ? args_json : "{}", rt->tools[i].userdata, is_error_out);
                return res ? res : pi_strdup("(empty tool result)");
            }
        }
    }
    if (is_error_out) *is_error_out = true;
    return err_str("unknown tool '%s'", tool_name);
}
