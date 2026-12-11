/* stb_image — drop stb_image.h anywhere in your include path.
   https://github.com/nothings/stb
   Define STB_IMAGE_IMPLEMENTATION exactly once in your project.
   If another TU already defines it, remove the line below. */
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "elm_status_bar.hpp"
#include "symbol.hpp"
#include "config/config.hpp"
#include "play_context.hpp"
#include "strings.hpp"

#include <cstdio>
#include <cstring>
#include <algorithm>    /* std::min */
#include <array>
#include <climits>
#include <cmath>
#include <memory>

// =============================================================================
// Tag / art extraction helpers
// =============================================================================
namespace {

    char path_buffer[FS_MAX_PATH] = "";
    char current_buffer[0x20] = "";
    char total_buffer[0x20] = "";

    void NullLastDot(char *str) {
        char *slash = strrchr(str, '/');
        char *filename = slash ? slash + 1 : str;
        char *dot = strrchr(filename, '.');
        if (dot && dot != filename) *dot = '\0';
    }

    static u32 be32(const u8 *p) {
        return ((u32)p[0]<<24)|((u32)p[1]<<16)|((u32)p[2]<<8)|(u32)p[3];
    }
    static u32 le32(const u8 *p) {
        return (u32)p[0]|((u32)p[1]<<8)|((u32)p[2]<<16)|((u32)p[3]<<24);
    }
    static u32 syncsafe(const u8 *p) {
        return ((u32)(p[0]&0x7F)<<21)|((u32)(p[1]&0x7F)<<14)|
               ((u32)(p[2]&0x7F)<<7) |(u32)(p[3]&0x7F);
    }

    static bool keycmp(const char *a, const char *b) {
        for (; *a && *b; ++a, ++b)
            if ((*a | 0x20) != (*b | 0x20)) return false;
        return *a == '\0' && *b == '\0';
    }

    struct ArtRegion {
        long   offset = -1;
        size_t size   = 0;
        bool   front  = false;
        bool valid() const { return offset >= 0 && size > 0; }
    };

    struct TrackTags {
        ArtRegion   art;
        std::string title;
        std::string artist;
    };

    static std::string extractID3String(const u8 *payload, size_t size) {
        if (size < 1) return {};
        u8 enc = payload[0];
        const u8 *s = payload + 1;
        size_t    n = size - 1;

        if (enc == 0 || enc == 3) {
            size_t len = 0;
            while (len < n && s[len]) len++;
            return std::string(reinterpret_cast<const char *>(s), len);
        }

        bool be = (enc == 2);
        size_t i = 0;
        if (enc == 1 && n >= 2) {
            if      (s[0] == 0xFE && s[1] == 0xFF) { be = true;  i = 2; }
            else if (s[0] == 0xFF && s[1] == 0xFE) { be = false; i = 2; }
        }
        std::string result;
        result.reserve(n / 2);
        for (; i + 1 < n; i += 2) {
            u16 cp = be ? (u16)((s[i] << 8) | s[i+1])
                        : (u16)(s[i] | (s[i+1] << 8));
            if (!cp) break;
            if      (cp < 0x80)  { result += (char)cp; }
            else if (cp < 0x800) { result += (char)(0xC0 | (cp >> 6));
                                   result += (char)(0x80 | (cp & 0x3F)); }
            else                 { result += (char)(0xE0 | (cp >> 12));
                                   result += (char)(0x80 | ((cp >> 6) & 0x3F));
                                   result += (char)(0x80 | (cp & 0x3F)); }
        }
        return result;
    }

    static bool skipID3String(FILE *f, long end, bool wide) {
        for (long pos = ftell(f); pos >= 0 && end - pos >= (wide ? 2 : 1);) {
            const int first = fgetc(f);
            const int second = wide ? fgetc(f) : 0;
            if (first == EOF || second == EOF) return false;
            if (first == 0 && second == 0) return true;
            pos += wide ? 2 : 1;
        }
        return false;
    }

    static void readID3Picture(FILE *f, long end, u8 version, u8 flags, ArtRegion &art) {
        // Compressed, encrypted and unsynchronised frames need a different byte stream.
        if ((version == 3 && (flags & 0xC0)) || (version == 4 && (flags & 0x0E))) return;
        const int prefix = version == 3 ? ((flags & 0x20) ? 1 : 0)
                         : version == 4 ? ((flags & 0x40) ? 1 : 0) + ((flags & 0x01) ? 4 : 0)
                         : 0;
        if (end - ftell(f) < prefix + 3 || fseek(f, prefix, SEEK_CUR) != 0) return;

        const int encoding = fgetc(f);
        if (encoding < 0 || encoding > 3) return;
        u8 format[4];
        if (version == 2) {
            if (end - ftell(f) < 5 || fread(format, 1, 3, f) != 3
                || memcmp(format, "-->", 3) == 0) return;
        } else {
            const long mime = ftell(f);
            if (mime < 0 || end - mime < 3) return;
            if (end - mime >= 4 && fread(format, 1, 4, f) == 4
                && memcmp(format, "-->", 4) == 0) return;
            if (fseek(f, mime, SEEK_SET) != 0 || !skipID3String(f, end, false)) return;
        }
        if (ftell(f) >= end) return;
        const int type = fgetc(f);
        if (type == EOF || (art.valid() && type != 3)) return;
        if (!skipID3String(f, end, encoding == 1 || encoding == 2)) return;

        const long start = ftell(f);
        if (start >= 0 && start < end) art = {start, static_cast<size_t>(end - start), type == 3};
    }

    /* Streaming ID3 frame scanner — reads directly from FILE.
     * 'ver' is the ID3 major version (2, 3, or 4); 'end' is the absolute file
     * offset one byte past the last byte of the ID3 tag block.
     * Records art region as an absolute file offset so the decoder can seek straight
     * to it without keeping the tag data alive. */
    static void scanID3Stream(FILE *f, u8 ver, long end, bool wantArt, TrackTags &tags) {
        constexpr size_t kTextMax = 512;
        u8 textBuf[kTextMax];

        while (true) {
            if ((!wantArt || tags.art.front) && !tags.title.empty() && !tags.artist.empty()) break;

            const long here = ftell(f);
            if (here < 0) break;

            if (ver == 2) {
                if (here + 6 > end) break;
                u8 fh[6];
                if (fread(fh,1,6,f) != 6 || !fh[0]) break;
                const u32 sz = ((u32)fh[3]<<16)|((u32)fh[4]<<8)|(u32)fh[5];
                if (sz == 0 || here + 6 + (long)sz > end) break;
                const long frameEnd = here + 6 + (long)sz;

                if (wantArt && !tags.art.front && memcmp(fh,"PIC",3) == 0) {
                    readID3Picture(f, frameEnd, ver, 0, tags.art);
                } else if (tags.title.empty() && memcmp(fh,"TT2",3) == 0) {
                    const size_t rd = std::min((size_t)sz, kTextMax);
                    if (fread(textBuf,1,rd,f) == rd)
                        tags.title = extractID3String(textBuf, rd);
                } else if (tags.artist.empty() && memcmp(fh,"TP1",3) == 0) {
                    const size_t rd = std::min((size_t)sz, kTextMax);
                    if (fread(textBuf,1,rd,f) == rd)
                        tags.artist = extractID3String(textBuf, rd);
                }
                fseek(f, frameEnd, SEEK_SET);

            } else { /* v2.3 / v2.4 */
                if (here + 10 > end) break;
                u8 fh[10];
                if (fread(fh,1,10,f) != 10 || !fh[0]) break;
                const u32 sz = (ver == 4) ? syncsafe(fh+4) : be32(fh+4);
                if (sz == 0) continue; /* zero-size padding frame; header already consumed */
                if (sz > static_cast<unsigned long>(end - here - 10)) break;
                const long frameEnd = here + 10 + (long)sz;

                if (wantArt && !tags.art.front && memcmp(fh,"APIC",4) == 0) {
                    readID3Picture(f, frameEnd, ver, fh[9], tags.art);
                } else if (tags.title.empty() && memcmp(fh,"TIT2",4) == 0) {
                    const size_t rd = std::min((size_t)sz, kTextMax);
                    if (fread(textBuf,1,rd,f) == rd)
                        tags.title = extractID3String(textBuf, rd);
                } else if (tags.artist.empty() && memcmp(fh,"TPE1",4) == 0) {
                    const size_t rd = std::min((size_t)sz, kTextMax);
                    if (fread(textBuf,1,rd,f) == rd)
                        tags.artist = extractID3String(textBuf, rd);
                }
                fseek(f, frameEnd, SEEK_SET);
            }
        }
    }

    static TrackTags readID3Tags(FILE *f, long limit, bool wantArt) {
        const long start = ftell(f);
        u8 hdr[10];
        if (start < 0 || limit - start < 10) return {};
        if (fread(hdr,1,10,f) != 10 || memcmp(hdr,"ID3",3) != 0) return {};
        const u8  ver     = hdr[3];
        const u8  flags   = hdr[5];
        const u32 tagSize = syncsafe(hdr + 6);
        if (ver < 2 || ver > 4 || (ver == 2 && (flags & 0x40))
            || tagSize > 32u * 1024u * 1024u
            || tagSize > static_cast<unsigned long>(limit - start - 10)) return {};
        const long end = start + 10 + static_cast<long>(tagSize);

        /* Skip extended header (ID3v2.3/v2.4 only). */
        if ((flags & 0x40) && ver >= 3) {
            u8 ex[4];
            if (tagSize < 4 || fread(ex,1,4,f) != 4) return {};
            const u32 exSz = (ver == 4) ? syncsafe(ex) : be32(ex);
            if (ver == 4 && exSz < 4) return {};
            const u32 remaining = ver == 4 ? exSz - 4 : exSz;
            if (remaining > tagSize - 4 || fseek(f, static_cast<long>(remaining), SEEK_CUR) != 0)
                return {};
        }

        TrackTags tags;
        scanID3Stream(f, ver, end, wantArt && !(flags & 0x80), tags);
        return tags;
    }

    static void readFLACVorbisComment(FILE *f, u32 blkLen,
                                      std::string &title, std::string &artist) {
        u8 tmp[4];
        if (fread(tmp,1,4,f)!=4) return;
        u32 vlen = le32(tmp);
        if (vlen > blkLen) return;
        fseek(f, (long)vlen, SEEK_CUR);

        if (fread(tmp,1,4,f)!=4) return;
        u32 count = le32(tmp);
        if (count > 2000) return;

        char buf[512];
        for (u32 i = 0; i < count; i++) {
            if (fread(tmp,1,4,f)!=4) return;
            u32 clen = le32(tmp);
            if (clen == 0) continue;
            if (clen > 65536) { fseek(f, (long)clen, SEEK_CUR); continue; }

            size_t toRead = std::min((size_t)clen, sizeof(buf)-1);
            if (fread(buf, 1, toRead, f) != toRead) return;
            buf[toRead] = '\0';
            if (clen > (u32)toRead) fseek(f, (long)(clen - toRead), SEEK_CUR);

            char *eq = strchr(buf, '=');
            if (!eq) continue;
            *eq = '\0';
            const char *val = eq + 1;

            if      (title.empty()  && keycmp(buf, "TITLE"))  title  = val;
            else if (artist.empty() && keycmp(buf, "ARTIST")) artist = val;

            if (!title.empty() && !artist.empty()) return;
        }
    }

    static void readFLACPicture(FILE *f, u32 len, ArtRegion &art) {
        if (len < 32) return;
        u8 header[8];
        if (fread(header, 1, sizeof(header), f) != sizeof(header)) return;
        const bool front = be32(header) == 3;
        const u32 mimeLen = be32(header + 4);
        if ((!front && art.valid()) || mimeLen > len - 32) return;

        u8 value[4];
        if (mimeLen == 3) {
            if (fread(value, 1, 3, f) != 3 || memcmp(value, "-->", 3) == 0) return;
        } else if (fseek(f, static_cast<long>(mimeLen), SEEK_CUR) != 0) {
            return;
        }
        if (fread(value, 1, 4, f) != 4) return;
        const u32 descriptionLen = be32(value);
        if (descriptionLen > len - 32 - mimeLen
            || fseek(f, static_cast<long>(descriptionLen) + 16, SEEK_CUR) != 0
            || fread(value, 1, 4, f) != 4) return;

        const u32 imageLen = be32(value);
        const long offset = ftell(f);
        if (offset >= 0 && imageLen > 0 && imageLen <= len - 32 - mimeLen - descriptionLen)
            art = {offset, imageLen, front};
    }

    static TrackTags readTagsFLAC(FILE *f, bool wantArt) {
        TrackTags tags;
        fseek(f, 4, SEEK_SET);
        u8 bh[4];
        while (fread(bh,1,4,f)==4) {
            bool last = (bh[0]&0x80)!=0;
            u8   type = bh[0]&0x7F;
            u32  len  = ((u32)bh[1]<<16)|((u32)bh[2]<<8)|(u32)bh[3];
            if (len > 16*1024*1024) break;
            long blockDataStart = ftell(f);

            if (type == 6 && wantArt && !tags.art.front)
                readFLACPicture(f, len, tags.art);
            else if (type == 4 && (tags.title.empty() || tags.artist.empty()))
                readFLACVorbisComment(f, len, tags.title, tags.artist);

            if (last) break;
            if ((!wantArt || tags.art.front) && !tags.title.empty() && !tags.artist.empty()) break;
            fseek(f, blockDataStart + (long)len, SEEK_SET);
        }
        return tags;
    }

    static TrackTags readTagsWAV(FILE *f, bool wantArt) {
        fseek(f, 12, SEEK_SET);
        u8 ch[8];
        while (fread(ch,1,8,f) == 8) {
            const u32 sz = le32(ch+4);
            if (memcmp(ch,"id3 ",4) == 0 || memcmp(ch,"ID3 ",4) == 0) {
                const long chunkStart = ftell(f);
                if (chunkStart < 0 || sz > static_cast<unsigned long>(LONG_MAX - chunkStart)) return {};
                return readID3Tags(f, chunkStart + static_cast<long>(sz), wantArt);
            }
            const auto skip = static_cast<unsigned long long>(sz) + (sz & 1);
            if (skip > LONG_MAX || fseek(f, static_cast<long>(skip), SEEK_CUR) != 0) break;
        }
        return {};
    }

    struct FileRegion { FILE *f; long start; long end; };

    static int  fr_read(void *u, char *buf, int n) {
        auto *r = static_cast<FileRegion*>(u);
        const long pos = ftell(r->f);
        if (pos < r->start) return 0;
        const long avail = r->end - pos;
        if (avail <= 0) return 0;
        if (n > (int)avail) n = (int)avail;
        return (int)fread(buf, 1, (size_t)n, r->f);
    }
    static void fr_skip(void *u, int n) {
        auto *r = static_cast<FileRegion*>(u);
        const long pos = ftell(r->f);
        if (pos < r->start || pos > r->end) return;
        fseek(r->f, std::clamp(static_cast<long>(n), r->start - pos, r->end - pos), SEEK_CUR);
    }
    static int  fr_eof(void *u) {
        auto *r = static_cast<FileRegion*>(u);
        const long pos = ftell(r->f);
        return pos < r->start || pos >= r->end || feof(r->f);
    }
    static constexpr stbi_io_callbacks k_stbi_cbs = { fr_read, fr_skip, fr_eof };

    static void toRGBA4444_from_RGB(const u8 *src, int sw, int sh, int d, u8 *dst) {
        const float x_scale = (float)(sw - 1) / (float)(d - 1);
        const float y_scale = (float)(sh - 1) / (float)(d - 1);
    
        for (int y = 0; y < d; y++) {
            const float fy = y * y_scale;
            const int   y0 = (int)fy;
            const int   y1 = y0 + 1 < sh ? y0 + 1 : y0;
            const float yw = fy - y0;
    
            const u8 *row0 = src + y0 * sw * 3;
            const u8 *row1 = src + y1 * sw * 3;
            u8 *out = dst + y * d * 2;
    
            for (int x = 0; x < d; x++) {
                const float fx = x * x_scale;
                const int   x0 = (int)fx;
                const int   x1 = x0 + 1 < sw ? x0 + 1 : x0;
                const float xw = fx - x0;
    
                // 4-sample bilinear blend per channel
                const u8 *p00 = row0 + x0 * 3;
                const u8 *p10 = row0 + x1 * 3;
                const u8 *p01 = row1 + x0 * 3;
                const u8 *p11 = row1 + x1 * 3;
    
                const float w00 = (1.0f - xw) * (1.0f - yw);
                const float w10 = xw           * (1.0f - yw);
                const float w01 = (1.0f - xw) * yw;
                const float w11 = xw           * yw;
    
                const u8 r = (u8)(p00[0]*w00 + p10[0]*w10 + p01[0]*w01 + p11[0]*w11 + 0.5f);
                const u8 g = (u8)(p00[1]*w00 + p10[1]*w10 + p01[1]*w01 + p11[1]*w11 + 0.5f);
                const u8 b = (u8)(p00[2]*w00 + p10[2]*w10 + p01[2]*w01 + p11[2]*w11 + 0.5f);
    
                out[x*2  ] = ((r >> 4) << 4) | (g >> 4);
                out[x*2+1] = ((b >> 4) << 4) | 0xF;
            }
        }
    }

    // =========================================================================
    // Streaming JPEG decode — no iw×ih×3 output buffer
    // =========================================================================
    //
    // stb_image's load_jpeg_image() allocates iw×ih×n bytes for the full RGB
    // output before scaling.  The YCbCr→RGB loop inside it already processes
    // one row at a time, so we can replace the big allocation with a single
    // row buffer and call a user callback after each row.
    //
    // NOTE: stbi__decode_jpeg_image() still allocates the YCbCr component
    // rasters (≈ iw×ih×1.5 for 4:2:0), which is unavoidable without rewriting
    // the JPEG MCU decoder.  But eliminating the RGB output buffer saves
    // iw×ih×3 bytes — a 3× reduction in peak heap pressure for large art.
    //
    // Because STB_IMAGE_IMPLEMENTATION is defined in this TU, all internal
    // stb_image types (stbi__jpeg, stbi__resample, …) and static helpers
    // (stbi__decode_jpeg_image, resample_row_1, …) are accessible here.

    using JpegRowCb = void(*)(void *ud, int sy, int img_w, const stbi_uc *rgb3);

    /* Returns true on success.  out_w / out_h are filled with the decoded
     * image dimensions (available after the call, before any frees).       */
    static bool stream_jpeg(const stbi_io_callbacks *cbs, FileRegion *fr,
                            int *out_w, int *out_h,
                            JpegRowCb cb, void *ud)
    {
        stbi__context ctx;
        stbi__start_callbacks(&ctx,
            const_cast<stbi_io_callbacks*>(cbs),
            static_cast<void*>(fr));

        stbi__jpeg *j = static_cast<stbi__jpeg*>(malloc(sizeof(stbi__jpeg)));
        if (!j) return false;
        memset(j, 0, sizeof(stbi__jpeg));
        j->s = &ctx;
        stbi__setup_jpeg(j);

        /* Decode all MCUs → YCbCr component rasters.
         * This is where the per-image memory lives; we cannot avoid it
         * without rewriting the JPEG MCU scan loop.                     */
        if (!stbi__decode_jpeg_image(j)) {
            stbi__cleanup_jpeg(j);
            free(j);
            return false;
        }

        const int img_x   = (int)ctx.img_x;
        const int img_y   = (int)ctx.img_y;
        if (out_w) *out_w = img_x;
        if (out_h) *out_h = img_y;

        const int n        = (ctx.img_n >= 3) ? 3 : 1;
        const int is_rgb   = (ctx.img_n == 3) &&
                             (j->rgb == 3 ||
                              (j->app14_color_transform == 0 && !j->jfif));
        const int decode_n = (ctx.img_n == 3 && n < 3 && !is_rgb)
                             ? 1 : ctx.img_n;
        if (decode_n <= 0) { stbi__cleanup_jpeg(j); free(j); return false; }

        /* Set up chroma upsamplers — identical to load_jpeg_image. */
        stbi__resample res_comp[4];
        for (int k = 0; k < decode_n; ++k) {
            stbi__resample *r = &res_comp[k];
            j->img_comp[k].linebuf =
                static_cast<stbi_uc*>(malloc(img_x + 3));
            if (!j->img_comp[k].linebuf) {
                stbi__cleanup_jpeg(j); free(j); return false;
            }
            r->hs      = j->img_h_max / j->img_comp[k].h;
            r->vs      = j->img_v_max / j->img_comp[k].v;
            r->ystep   = r->vs >> 1;
            r->w_lores = (img_x + r->hs - 1) / r->hs;
            r->ypos    = 0;
            r->line0   = r->line1 = j->img_comp[k].data;
            if      (r->hs == 1 && r->vs == 1) r->resample = resample_row_1;
            else if (r->hs == 1 && r->vs == 2) r->resample = stbi__resample_row_v_2;
            else if (r->hs == 2 && r->vs == 1) r->resample = stbi__resample_row_h_2;
            else if (r->hs == 2 && r->vs == 2) r->resample = j->resample_row_hv_2_kernel;
            else                               r->resample = stbi__resample_row_generic;
        }

        /* KEY: allocate ONE row instead of img_x * img_y * n bytes. */
        stbi_uc *rowbuf = static_cast<stbi_uc*>(malloc(n * img_x + 1));
        if (!rowbuf) { stbi__cleanup_jpeg(j); free(j); return false; }

        for (int sy = 0; sy < img_y; ++sy) {
            stbi_uc *out      = rowbuf;
            stbi_uc *coutput[4] = {};

            for (int k = 0; k < decode_n; ++k) {
                stbi__resample *r = &res_comp[k];
                const int y_bot  = r->ystep >= (r->vs >> 1);
                coutput[k] = r->resample(j->img_comp[k].linebuf,
                                         y_bot ? r->line1 : r->line0,
                                         y_bot ? r->line0 : r->line1,
                                         r->w_lores, r->hs);
                if (++r->ystep >= r->vs) {
                    r->ystep = 0;
                    r->line0 = r->line1;
                    if (++r->ypos < j->img_comp[k].y)
                        r->line1 += j->img_comp[k].w2;
                }
            }

            /* YCbCr→RGB: verbatim copy of load_jpeg_image's inner block. */
            if (n >= 3) {
                stbi_uc *y = coutput[0];
                if (ctx.img_n == 3) {
                    if (is_rgb) {
                        for (int i = 0; i < img_x; ++i) {
                            out[0]=y[i]; out[1]=coutput[1][i]; out[2]=coutput[2][i];
                            out += 3;
                        }
                    } else {
                        j->YCbCr_to_RGB_kernel(
                            out, y, coutput[1], coutput[2], img_x, n);
                    }
                } else if (ctx.img_n == 4) {
                    if (j->app14_color_transform == 0) {             /* CMYK */
                        for (int i = 0; i < img_x; ++i) {
                            stbi_uc m = coutput[3][i];
                            out[0] = stbi__blinn_8x8(coutput[0][i], m);
                            out[1] = stbi__blinn_8x8(coutput[1][i], m);
                            out[2] = stbi__blinn_8x8(coutput[2][i], m);
                            out[3] = 255; out += n;
                        }
                    } else if (j->app14_color_transform == 2) {      /* YCCK */
                        j->YCbCr_to_RGB_kernel(
                            out, y, coutput[1], coutput[2], img_x, n);
                        for (int i = 0; i < img_x; ++i) {
                            stbi_uc m = coutput[3][i];
                            out[0] = stbi__blinn_8x8(255 - out[0], m);
                            out[1] = stbi__blinn_8x8(255 - out[1], m);
                            out[2] = stbi__blinn_8x8(255 - out[2], m);
                            out += n;
                        }
                    } else {
                        j->YCbCr_to_RGB_kernel(
                            out, y, coutput[1], coutput[2], img_x, n);
                    }
                } else {
                    for (int i = 0; i < img_x; ++i) {
                        out[0]=out[1]=out[2]=coutput[0][i]; out[3]=255; out+=n;
                    }
                }
            } else {
                /* Grayscale / alpha output (n < 3). */
                if (is_rgb) {
                    for (int i = 0; i < img_x; ++i)
                        *out++ = stbi__compute_y(
                            coutput[0][i], coutput[1][i], coutput[2][i]);
                } else {
                    stbi_uc *yc = coutput[0];
                    for (int i = 0; i < img_x; ++i) *out++ = yc[i];
                }
            }

            cb(ud, sy, img_x, rowbuf);
        }

        free(rowbuf);
        stbi__cleanup_jpeg(j);
        free(j);
        return true;
    }

    // -------------------------------------------------------------------------
    // Box-filter accumulator: collects decoded RGB rows and writes RGBA4444.
    // -------------------------------------------------------------------------
    // Maximum output square size we support via stack-allocated vacc.
    // ArtSize() on Switch overlay ≈ 376 px — well within this limit.
    static constexpr int kAccMaxSz = 512;

    struct ArtAccum {
        u8  *out4444;          /* m_art_rgba4444.data()                  */
        int  dst;              /* output square size (pixels)             */
        int  sw, sh;           /* source image dimensions                 */
        u32  vacc[kAccMaxSz * 3]; /* RGB sums for current output row      */
        u32  vcnt;             /* source rows accumulated so far          */
        int  cur_oy;           /* output row we're currently filling      */
    };

    static void flush_accum(ArtAccum &a, int next_row) {
        if (a.vcnt == 0) return;
        u8 *row = a.out4444 + a.cur_oy * a.dst * 2;
        for (int ox = 0; ox < a.dst; ++ox) {
            const u8 r = (u8)((a.vacc[ox*3  ] + a.vcnt/2) / a.vcnt);
            const u8 g = (u8)((a.vacc[ox*3+1] + a.vcnt/2) / a.vcnt);
            const u8 b = (u8)((a.vacc[ox*3+2] + a.vcnt/2) / a.vcnt);
            row[ox*2  ] = ((r >> 4) << 4) | (g >> 4);
            row[ox*2+1] = ((b >> 4) << 4) | 0xF;
        }
        const size_t stride = static_cast<size_t>(a.dst) * 2;
        for (int y = a.cur_oy + 1; y < next_row; ++y)
            memcpy(a.out4444 + y * stride, row, stride);
        memset(a.vacc, 0, sizeof(u32) * a.dst * 3);
        a.vcnt = 0;
    }

    static void art_row_cb(void *ud, int sy, int sw, const stbi_uc *rgb) {
        ArtAccum &a = *static_cast<ArtAccum*>(ud);
        const int oy = (int)((long long)sy * a.dst / a.sh);

        if (oy != a.cur_oy) {
            flush_accum(a, oy);
            a.cur_oy = oy;
        }

        /* Horizontal box filter: for each output column, average the
         * source pixels that map into it.  For typical art (1000 px source
         * → 376 px output) each column covers ≈2-3 source pixels.         */
        for (int ox = 0; ox < a.dst; ++ox) {
            int xs = ox * sw / a.dst;
            int xe = (ox + 1) * sw / a.dst;
            if (xe <= xs) xe = xs + 1;
            u32 sr = 0, sg = 0, sb = 0;
            for (int x = xs; x < xe; ++x) {
                sr += rgb[x*3]; sg += rgb[x*3+1]; sb += rgb[x*3+2];
            }
            const u32 cnt = (u32)(xe - xs);
            a.vacc[ox*3  ] += (sr + cnt/2) / cnt;
            a.vacc[ox*3+1] += (sg + cnt/2) / cnt;
            a.vacc[ox*3+2] += (sb + cnt/2) / cnt;
        }
        ++a.vcnt;
    }

    static void roundAlbumCorners(u8 *pixels, int size) {
        const int radius = std::min(14, size / 4);
        for (int y = 0; y < radius; ++y) {
            for (int x = 0; x < radius; ++x) {
                const float dx = radius - x - 0.5f;
                const float dy = radius - y - 0.5f;
                const float edge = radius + 0.5f - std::sqrt(dx * dx + dy * dy);
                const u8 alpha = static_cast<u8>(std::clamp(edge, 0.0f, 1.0f) * 15.0f + 0.5f);
                for (const int row : {y, size - 1 - y}) {
                    for (const int col : {x, size - 1 - x}) {
                        u8 &ba = pixels[(row * size + col) * 2 + 1];
                        ba = (ba & 0xF0) | alpha;
                    }
                }
            }
        }
    }

    static void buildAlbumBackground(const u8 *art, int size, u8 *output, int width, int height) {
        constexpr int gridSide = 24;
        using Rgb = std::array<float, 3>;
        using Grid = std::array<std::array<Rgb, gridSide>, gridSide>;
        Grid samples;
        Grid scratch;
        for (int y = 0; y < gridSide; ++y) {
            const int sy = (2 * y + 1) * size / (2 * gridSide);
            for (int x = 0; x < gridSide; ++x) {
                const int sx = (2 * x + 1) * size / (2 * gridSide);
                const u8 *p = art + (sy * size + sx) * 2;
                samples[y][x] = {float(p[0] >> 4), float(p[0] & 15), float(p[1] >> 4)};
            }
        }

        // Blur the small image first, then scale it to the player frame.
        constexpr std::array<int, 5> weights{1, 4, 6, 4, 1};
        for (const bool horizontal : {true, false}) {
            const Grid &in = horizontal ? samples : scratch;
            Grid &out = horizontal ? scratch : samples;
            for (int y = 0; y < gridSide; ++y) {
                for (int x = 0; x < gridSide; ++x) {
                    Rgb sum{};
                    for (int tap = 0; tap < static_cast<int>(weights.size()); ++tap) {
                        const int offset = (tap - 2) * 2;
                        const int sx = std::clamp(x + (horizontal ? offset : 0), 0, gridSide - 1);
                        const int sy = std::clamp(y + (horizontal ? 0 : offset), 0, gridSide - 1);
                        for (int c = 0; c < 3; ++c)
                            sum[c] += in[sy][sx][c] * weights[tap] / 16.0f;
                    }
                    out[y][x] = sum;
                }
            }
        }

        constexpr u8 dither[4][4]{{0, 8, 2, 10}, {12, 4, 14, 6},
                                  {3, 11, 1, 9}, {15, 7, 13, 5}};
        const float xScale = (gridSide - 1.0f) / std::max(width - 1, 1);
        const float yScale = (gridSide - 1.0f) / std::max(height - 1, 1);
        for (int y = 0; y < height; ++y) {
            const float sy = y * yScale;
            const int y0 = std::min(static_cast<int>(sy), gridSide - 1);
            const int y1 = std::min(y0 + 1, gridSide - 1);
            for (int x = 0; x < width; ++x) {
                const float sx = x * xScale;
                const int x0 = std::min(static_cast<int>(sx), gridSide - 1);
                const int x1 = std::min(x0 + 1, gridSide - 1);
                const float threshold = (dither[y & 3][x & 3] + 0.5f) / 16.0f;
                u8 rgb[3];
                for (int c = 0; c < 3; ++c) {
                    const float top = std::lerp(samples[y0][x0][c], samples[y0][x1][c], sx - x0);
                    const float bottom = std::lerp(samples[y1][x0][c], samples[y1][x1][c], sx - x0);
                    // Dim the blurred layer so the title and controls stay readable.
                    rgb[c] = static_cast<u8>(std::lerp(top, bottom, sy - y0) * 0.52f + threshold);
                }
                *output++ = (rgb[0] << 4) | rgb[1];
                *output++ = (rgb[2] << 4) | 0xF;
            }
        }
    }

} // namespace

// =============================================================================
// StatusBar
// =============================================================================

StatusBar::StatusBar() : m_show_album_art(config::get_show_album_art()) {
    i18n::syncFromConfig();
    if (R_FAILED(tuneGetStatus(&this->m_playing)))
        this->m_playing = false;
    if (R_FAILED(tuneGetRepeatMode(&this->m_repeat)))
        this->m_repeat = TuneRepeatMode_Off;
    if (R_FAILED(tuneGetShuffleMode(&this->m_shuffle)))
        this->m_shuffle = TuneShuffleMode_Off;

    if (R_SUCCEEDED(tuneGetCurrentQueueItem(path_buffer, FS_MAX_PATH, &this->m_stats))) {
        if (this->m_playing) {
            tuneGetWaveform(this->m_waveform, 256);
        } else {
            std::memset(this->m_waveform, 0, sizeof(this->m_waveform));
        }
        m_last_full_path = path_buffer;
        NullLastDot(path_buffer);
        const char *slash = std::strrchr(path_buffer, '/');
        m_song_title_str = slash ? (slash + 1) : path_buffer;
        m_artist_str     = i18n::t(i18n::Str::UnknownArtist);
    } else {
        path_buffer[0]   = '\0';
        this->m_stats    = {};
        m_song_title_str = "";   /* ⋯ */
        m_artist_str     = "";
    }

    m_isItem = false;
}

// ---------------------------------------------------------------------------

tsl::elm::Element *StatusBar::requestFocus(tsl::elm::Element *oldFocus, tsl::FocusDirection direction) {
    /* Tesla calls requestFocus(nullptr, None) to re-confirm focus on the
       active element after onClick returns true — oldFocus is NOT 'this'.
       Guard on m_focused + None direction instead: if we're already the
       focused element and no directional navigation is incoming, preserve
       m_active_btn exactly as-is so Up/Down zone transitions survive. */
    if (this->m_focused && direction == tsl::FocusDirection::None)
        return this;

    if (direction == tsl::FocusDirection::Right)
        m_active_btn = 0;
    else if (direction == tsl::FocusDirection::Left)
        m_active_btn = 4;
    else
        m_active_btn = 2;
    return this;
}

// ---------------------------------------------------------------------------
bool StatusBar::onClick(u64 keys) {
    if (keys & HidNpadButton_A) {
        /* KEY_R held = navigation mode: block OK so accidental presses
           don't activate buttons while the user is reaching for a page nav. */
        if (m_r_held) return true;
        if (m_active_btn != 5) {
            /* Determine sound BEFORE the action mutates state. */
            std::atomic<bool>& sound = [&]() -> std::atomic<bool>& {
                switch (m_active_btn) {
                    case 0: return (m_shuffle == TuneShuffleMode_Off) ? triggerOnSound : triggerOffSound;
                    case 1: return triggerOffSound;
                    case 2: return m_playing ? triggerOffSound : triggerOnSound;
                    case 3: return triggerOnSound;
                    case 4: return (static_cast<TuneRepeatMode>((m_repeat + 1) % TuneRepeatMode_Count) == TuneRepeatMode_Off) ? triggerOffSound : triggerOnSound;
                    default: return triggerOnSound;
                }
            }();
            ActivateButton(m_active_btn);
            triggerClickAnimation();
            triggerFeedbackImpl(triggerRumbleClick, sound);
        }
        return true;
    }
    if (keys & KEY_UP) {
        if (m_r_held) return true;  /* R held = nav mode, ignore vertical movement */
        /* From the button row → move focus up to the seek bar. */
        if (m_active_btn != 5) {
            m_active_btn = 5;
            m_hold_start_ns  = 0;
            m_last_repeat_ns = 0;
            triggerNavigationFeedback();
        }
        return true;  /* always consume — prevents List wrap-around */
    }
    if (keys & KEY_DOWN) {
        if (m_r_held) return true;  /* R held = nav mode, ignore vertical movement */
        if (m_active_btn == 5) {
            /* From seek bar → drop back down to the play button.
               Cancel any in-progress controller scrub without committing. */
            m_active_btn = 2;
            m_hold_start_ns  = 0;
            m_last_repeat_ns = 0;
            if (m_ctrl_scrubbing) {
                m_ctrl_scrubbing = false;
                m_seeking        = false;
            }
            triggerNavigationFeedback();
            return true;
        }
        /* On the button row — consume with no effect, no wrap-around. */
        return true;
    }
    if (keys & KEY_RIGHT) {
        if (m_active_btn == 5) { NudgeSeek(+1, 5); return true; }
        if (m_active_btn < 4) {
            m_active_btn++;
            triggerNavigationFeedback();
        }
        else if (m_on_page_right) m_on_page_right();
        return true;
    }
    if (keys & KEY_LEFT) {
        if (m_r_held) return true;  /* R held = nav mode, ignore */
        if (m_active_btn == 5) { NudgeSeek(-1, 5); return true; }
        if (m_active_btn > 0) {
            m_active_btn--;
            triggerNavigationFeedback();
            return true;
        }
        return false;
    }
    return false;
}

// ---------------------------------------------------------------------------
// draw
// ---------------------------------------------------------------------------
bool StatusBar::drawAlbumBackground(tsl::gfx::Renderer *renderer) {
    if (m_art_rgba4444.empty()) return false;
    const int width = tsl::cfg::FramebufferWidth;
    const int height = tsl::cfg::FramebufferHeight;
    if (width <= 0 || height <= 0) return false;

    if (width != m_background_width || height != m_background_height) {
        m_album_background.reset();
        m_background_width = width;
        m_background_height = height;
        m_album_background.reset(static_cast<u8 *>(std::malloc(static_cast<size_t>(width) * height * 2)));
        if (m_album_background)
            buildAlbumBackground(m_art_rgba4444.data(), m_art_loaded_size,
                                 m_album_background.get(), width, height);
    }
    if (!m_album_background) return false;

    if (tsl::gfx::Renderer::s_opacity < 1.0f)
        renderer->fillScreen(tsl::Color{0, 0, 0, 0});
    renderer->drawBitmapRGBA4444(0, 0, width, height, m_album_background.get(),
                                 tsl::gfx::Renderer::s_opacity, false);
    return true;
}

void StatusBar::draw(tsl::gfx::Renderer *renderer) {
    const s32 art_sz  = artSize(this->getWidth());
    const s32 art_off = ArtOffset();
    const s32 avail_w = this->getWidth() - 30;
    const s32 art_x = this->getX() + 15 + (avail_w - art_sz) / 2;
    const s32 art_y = this->getY() + 11;

    if (art_sz > 0 && m_art_loaded_size == art_sz && !m_art_rgba4444.empty()) {
        renderer->drawBitmapRGBA4444(art_x, art_y, art_sz, art_sz, m_art_rgba4444.data(),
                                     tsl::gfx::Renderer::s_opacity, false);
    } else if (art_sz > 0) {
        constexpr s32 border = 4;
        renderer->drawRectAdaptive(art_x, art_y, art_sz, art_sz, a(0xA000));
        renderer->drawRect(art_x, art_y, art_sz, border, a(0xffff));
        renderer->drawRect(art_x, art_y + art_sz - border, art_sz, border, a(0xffff));
        renderer->drawRect(art_x, art_y, border, art_sz, a(0xffff));
        renderer->drawRect(art_x + art_sz - border, art_y, border, art_sz, a(0xffff));

        constexpr u32 note_font = 120;
        constexpr const char *note = "\u266B";
        const auto [note_w, note_h] = renderer->getTextDimensions(note, false, note_font);
        const s32 note_x = art_x + (art_sz - static_cast<s32>(note_w)) / 2 - 2;
        const s32 note_y = art_y + (art_sz + static_cast<s32>(note_h)) / 2 - 12;
        renderer->drawString(note, false, note_x, note_y, note_font, tsl::style::color::ColorText);
    }

    /* --- Reactive audio visualizer ---
     * Drawn as a compact neon strip over the bottom of the album art instead
     * of consuming the text gap. This keeps the title/artist readable while
     * the bars still react immediately to the latest mono waveform snapshot. */
    if (avail_w > 20) {
        constexpr int kBars = 32;
        const s32 wave_x = art_sz > 20 ? art_x + 10 : this->getX() + 25;
        const s32 wave_w = (art_sz > 20 ? art_sz : avail_w) - 20;
        const s32 wave_h = 20;
        const s32 wave_y = art_y + (art_sz > 20 ? art_sz - 18 : 13);

        s32 peak = 256;
        s32 energy[kBars] = {};
        for (int bar = 0; bar < kBars; ++bar) {
            s32 sum = 0;
            for (int j = 0; j < 8; ++j)
                sum += std::abs(static_cast<s32>(m_waveform[bar * 8 + j]));
            energy[bar] = sum / 8;
            peak = std::max(peak, energy[bar]);
        }

        renderer->drawRectAdaptive(wave_x - 4, wave_y - wave_h / 2 - 3,
                                   wave_w + 8, wave_h + 6, a(0x7000));

        for (int bar = 0; bar < kBars; ++bar) {
            const u8 target = m_playing
                ? static_cast<u8>(std::clamp((energy[bar] * wave_h) / peak, 0, wave_h))
                : 0;
            if (target >= m_eq_bars[bar])
                m_eq_bars[bar] = target;
            else
                m_eq_bars[bar] = static_cast<u8>((m_eq_bars[bar] * 5) / 6);

            const s32 bar_w = std::max<s32>(2, wave_w / kBars - 2);
            const s32 bar_h = std::max<s32>(m_eq_bars[bar], m_eq_bars[bar] ? 2 : 0);
            if (bar_h > 0) {
                const u16 color = (bar & 1) ? 0x9DFF : 0x4CFF;
                renderer->drawRect(wave_x + (bar * wave_w / kBars),
                                   wave_y - bar_h / 2, bar_w, bar_h, a(color));
            }
        }
    }

    /* --- Song title (centered; scrolls when wider than available width) --- */
    if (this->m_text_width == 0) {
        const u32 titleW = renderer->drawString(m_song_title_str.c_str(), false,
                                                 0, 0, 23,
                                                 tsl::style::color::ColorTransparent).first;
        this->m_truncated = (s32)titleW > avail_w;
        if (this->m_truncated) {
            this->m_scroll_text = m_song_title_str + "       ";
            this->m_text_width  = renderer->drawString(this->m_scroll_text.c_str(), false,
                                                        0, 0, 23,
                                                        tsl::style::color::ColorTransparent).first;
            this->m_scroll_text += m_song_title_str;
        } else {
            this->m_text_width = titleW;
        }
    }

    const s32 title_y = this->getY() + layoutSpace(this->getWidth()) + 45;

    if (this->m_truncated) {
        renderer->enableScissoring(this->getX() + 15, title_y - 22, avail_w, 28);
        renderer->drawString(this->m_scroll_text.c_str(), false,
            this->getX() + 15 - this->m_scroll_offset, title_y, 23,
            tsl::style::color::ColorText);
        renderer->disableScissoring();

        if (this->m_counter == 120) {
            if (this->m_scroll_offset >= this->m_text_width) {
                this->m_scroll_offset = 0;
                this->m_counter       = 0;
            } else {
                this->m_scroll_offset++;
            }
        } else {
            this->m_counter++;
        }
    } else {
        const s32 cx = this->getX() + 15 + (avail_w - (s32)this->m_text_width) / 2;
        renderer->drawString(m_song_title_str.c_str(), false,
            cx, title_y, 23, tsl::style::color::ColorText);
    }

    /* --- Artist (centered, font 18; scrolls when wider than available width) --- */
    if (this->m_artist_width == 0) {
        const u32 aw = renderer->drawString(m_artist_str.c_str(), false,
                                             0, 0, 18,
                                             tsl::style::color::ColorTransparent).first;
        this->m_artist_truncated = (s32)aw > avail_w;
        if (this->m_artist_truncated) {
            this->m_artist_scroll_text = m_artist_str + "       ";
            this->m_artist_width       = renderer->drawString(this->m_artist_scroll_text.c_str(), false,
                                                               0, 0, 18,
                                                               tsl::style::color::ColorTransparent).first;
            this->m_artist_scroll_text += m_artist_str;
        } else {
            this->m_artist_width = aw ? aw : 1u;
        }
    }

    const s32 artist_y = title_y + 24;

    if (this->m_artist_truncated) {
        renderer->enableScissoring(this->getX() + 15, artist_y - 18, avail_w, 22);
        renderer->drawString(this->m_artist_scroll_text.c_str(), false,
            this->getX() + 15 - (s32)this->m_artist_scroll_offset, artist_y, 18,
            tsl::style::color::ColorText);
        renderer->disableScissoring();

        if (this->m_artist_counter == 120) {
            if (this->m_artist_scroll_offset >= this->m_artist_width) {
                this->m_artist_scroll_offset = 0;
                this->m_artist_counter       = 0;
            } else {
                this->m_artist_scroll_offset++;
            }
        } else {
            this->m_artist_counter++;
        }
    } else {
        const s32 ax = this->getX() + 15 + (avail_w - (s32)this->m_artist_width) / 2;
        renderer->drawString(m_artist_str.c_str(), false,
            ax, artist_y, 18, tsl::style::color::ColorText);
    }

    /* --- Seek bar --- */
    const s32 bar_off = art_off + 10;
    const s32 bar_x   = this->getX() + 15;
    const s32 bar_y   = this->getY() + bar_off + tsl::style::ListItemDefaultHeight + 5;
    const s32 bar_len = this->getWidth() - 30;

    renderer->drawRect(bar_x, bar_y, bar_len, 3, a(0xffff));

    const float thumb_pct = this->m_seeking ? this->m_seek_percentage : this->m_percentage;
    if (thumb_pct > 0.0f)
        renderer->drawRect(bar_x, bar_y - 2,
                           static_cast<s32>(bar_len * thumb_pct), 7, a(0xf00f));

    const s32 thumb_x = bar_x + static_cast<s32>(bar_len * thumb_pct);

    /* --- Seek-bar focus highlight (drawn behind thumb) --- */
    if (this->m_focused && m_active_btn == 5) {
        const u64    now_ns = ult::nowNs();
        const double t      = static_cast<double>(now_ns) / 1000000000.0;
        const auto   prog   = ((ult::cos(2.0 * ult::_M_PI * std::fmod(t, 1.0) - ult::_M_PI / 2) + 1.0) / 2.0);
        const auto   hcol   = m_r_held
            ? lerpColor(tsl::highlightColor3, tsl::highlightColor4, prog)
            : lerpColor(tsl::highlightColor1, tsl::highlightColor2, prog);
        /* Radius = thumb radius (7) + 4 px border. No black fill — highlight
           peeks out 4 px behind the white thumb circle. */
        renderer->drawCircle(thumb_x, bar_y + 2, 7 + 4, true, a(hcol));
    }

    renderer->drawCircle(thumb_x, bar_y + 2, 7, true, a(0xffff));

    /* --- Time labels --- */
    /* While controller-scrubbing, derive the preview time from m_seek_percentage
       so the left timestamp tracks the thumb in real time. */
    const s32 label_y = this->getY() + bar_off + CenterOfLine(1) + 9;

    if (m_ctrl_scrubbing && m_stats.total_frames > 0 && m_stats.sample_rate > 0) {
        const u32 preview_frame = static_cast<u32>(m_seek_percentage * float(m_stats.total_frames));
        const u32 preview_sec   = preview_frame / m_stats.sample_rate;
        char preview_buf[0x20];
        std::snprintf(preview_buf, sizeof(preview_buf), "%d:%02d", preview_sec / 60, preview_sec % 60);
        renderer->drawString(preview_buf, false,
            bar_x, label_y, 20, 0xffff);
    } else {
        renderer->drawString(current_buffer, false,
            bar_x, label_y, 20, 0xffff);
    }

    // Right-align the total duration to the bar's right edge.
    // Measure the actual text width so any duration string fits precisely.
    {
        const s32 bar_right = bar_x + bar_len;
        const s32 total_w   = static_cast<s32>(
            renderer->getTextDimensions(total_buffer, false, 20).first);
        renderer->drawString(total_buffer, false,
            bar_right - total_w, label_y, 20, 0xffff);
    }

    /* --- Focus highlight (button row) --- */
    if (this->m_focused && m_active_btn != 5) {
        const u64    now_ns = ult::nowNs();
        const double t      = static_cast<double>(now_ns) / 1000000000.0;
        const auto   progress = ((ult::cos(2.0 * ult::_M_PI * std::fmod(t, 1.0) - ult::_M_PI / 2) + 1.0) / 2.0);

        tsl::Color highlightColor;
        if (this->m_clickAnimationProgress > 0) {
            /* Replicate drawClickAnimation's color cycle exactly:
               highlightColor1 → clickColor → highlightColor2 */
            const double cp = (ult::cos(2.0 * ult::_M_PI * std::fmod(now_ns / 1000000000.0 - 0.25, 1.0)) + 1.0) / 2.0;
            tsl::Color c1 = tsl::highlightColor1;
            tsl::Color c2 = tsl::clickColor;
            if (cp >= 0.5) { c1 = tsl::clickColor; c2 = tsl::highlightColor2; }
            highlightColor = lerpColor(c1, c2, cp);
        } else if (m_r_held) {
            highlightColor = lerpColor(tsl::highlightColor3, tsl::highlightColor4, progress);
        } else {
            highlightColor = lerpColor(tsl::highlightColor1, tsl::highlightColor2, progress);
        }

        const auto [cx, cy] = ButtonCenter(m_active_btn);
        const s32 btn_r = (m_active_btn == 2) ? 24
                        : (m_active_btn == 0 || m_active_btn == 4) ? 18 : 20;

        // Compute saturation color for inner circle
        const u64 btnClickElapsed = (m_btn_click_idx == m_active_btn)
            ? (now_ns - m_btn_click_start_ns) : 0;
        float btnClickProgress = (m_btn_click_idx == m_active_btn)
            ? tsl::style::ListItemHighlightLength
              * (1.0f - (static_cast<float>(btnClickElapsed) / 500000000.0f))
            : 0.0f;
        if (btnClickProgress < 0.0f) btnClickProgress = 0.0f;

        tsl::Color innerColor = tsl::style::color::ColorClickAnimation;
        if (btnClickProgress > 0.0f) {
            const u8 sat = tsl::style::ListItemHighlightSaturation
                * (btnClickProgress / static_cast<float>(tsl::style::ListItemHighlightLength));
            tsl::Color animColor = {0xF, 0xF, 0xF, 0xF};
            if (tsl::invertBGClickColor) {
                animColor.r = 15 - sat;
                animColor.g = 15 - sat;
                animColor.b = 15 - sat;
            } else {
                animColor.r = sat;
                animColor.g = sat;
                animColor.b = sat;
            }
            animColor.a = innerColor.a;
            innerColor = animColor;
        }

        renderer->drawCircle(cx, cy, btn_r + 4, true, a(highlightColor));
        renderer->drawCircle(cx, cy, btn_r,     true, a(innerColor));
    }

    /* --- Touch-activated button saturation (unfocused or different from active_btn) --- */
    {
        const u64 now_ns = ult::nowNs();
        if (m_btn_click_idx >= 0) {
            const u64 btnClickElapsed = now_ns - m_btn_click_start_ns;
            float btnClickProgress = tsl::style::ListItemHighlightLength
                * (1.0f - (static_cast<float>(btnClickElapsed) / 500000000.0f));
            if (btnClickProgress < 0.0f) {
                btnClickProgress  = 0.0f;
                m_btn_click_idx   = -1;
            }
            if (btnClickProgress > 0.0f
                && (!this->m_focused || m_btn_click_idx != m_active_btn)) {
                auto [acx, acy] = ButtonCenter(m_btn_click_idx);
                const s32 abtn_r = (m_btn_click_idx == 2) ? 24
                                 : (m_btn_click_idx == 0 || m_btn_click_idx == 4) ? 18 : 20;
                const u8 sat = tsl::style::ListItemHighlightSaturation
                    * (btnClickProgress / static_cast<float>(tsl::style::ListItemHighlightLength));
                if (sat > 0) {
                    tsl::Color animColor = {0xF, 0xF, 0xF, sat};
                    renderer->drawCircle(acx, acy, abtn_r, true, a(animColor));
                }
            }
        }
    }

    /* --- Control symbols --- */
    const auto repeat_color = this->m_repeat ? tsl::onTextColor
                                              : tsl::offTextColor;
    if (this->m_repeat == TuneRepeatMode_One)
        symbol::repeat::one::symbol.draw(GetRepeatX(), GetRepeatY(), renderer, repeat_color);
    else
        symbol::repeat::all::symbol.draw(GetRepeatX(), GetRepeatY(), renderer, repeat_color);

    const auto shuffle_color = this->m_shuffle ? tsl::onTextColor
                                               : tsl::offTextColor;
    symbol::shuffle::symbol.draw(GetShuffleX(), GetShuffleY(), renderer, shuffle_color);
    symbol::prev::symbol.draw  (GetPrevX(),     GetPrevY(),    renderer, tsl::style::color::ColorText);
    this->GetPlaybackSymbol().draw(GetPlayStateX() + (this->m_playing ? 0 : 2),
                                   GetPlayStateY(), renderer, tsl::style::color::ColorText);
    symbol::next::symbol.draw  (GetNextX(),     GetNextY(),    renderer, tsl::style::color::ColorText);
}

// ---------------------------------------------------------------------------

void StatusBar::layout(u16 parentX, u16 parentY, u16 parentWidth, u16 parentHeight) {
    s32 new_w = this->getWidth() + 9;
    s32 new_h = layoutSpace(new_w) + 14 + tsl::style::ListItemDefaultHeight * 3;
    this->setBoundaries(parentX + 3, parentY, new_w, new_h);

    if (m_art_loaded_size != artSize(new_w) && !m_last_full_path.empty())
        loadTrackDetails(m_last_full_path.c_str());
}

// ---------------------------------------------------------------------------

#define TOUCHED(button) \
    (currX > (Get##button##X() - 30) && currX < (Get##button##X() + 30) && \
     currY > (Get##button##Y() - 30) && currY < (Get##button##Y() + 30))

bool StatusBar::onTouch(tsl::elm::TouchEvent event, s32 currX, s32 currY,
                         s32 prevX, s32 prevY, s32 initialX, s32 initialY) {
    s32 barX      = this->getX() + 15;
    s32 barY      = this->getY() + ArtOffset() + tsl::style::ListItemDefaultHeight + 1;
    s32 barLength = static_cast<s32>(this->getWidth() - 30);

    const float thumb_pct = this->m_seeking ? this->m_seek_percentage : this->m_percentage;
    const s32   thumbX    = barX + static_cast<s32>(barLength * thumb_pct);
    const bool  nearThumb = (std::abs(currX - thumbX) <= 20 && std::abs(currY - barY) <= 20);

    if (event == tsl::elm::TouchEvent::Touch && nearThumb) {
        this->m_seeking                = true;
        this->m_seek_feedback_last_pct = -1.f;
    }

    if (this->m_seeking) {
        s32 clampedX = std::max(barX, std::min(currX, barX + barLength));
        this->m_seek_percentage = float(clampedX - barX) / float(barLength);

        /* Update the timestamp display immediately so it tracks the thumb
           with no lag — same pattern as NudgeSeek on the controller path. */
        if (m_stats.total_frames > 0 && m_stats.sample_rate > 0) {
            const u32 sec = static_cast<u32>(m_seek_percentage * float(m_stats.total_frames))
                            / m_stats.sample_rate;
            std::snprintf(current_buffer, sizeof(current_buffer),
                          "%d:%02d", sec / 60, sec % 60);
        }

        if (event == tsl::elm::TouchEvent::Release) {
            tuneSeek(static_cast<u32>(this->m_seek_percentage * float(this->m_stats.total_frames)));
            this->m_percentage = this->m_seek_percentage;
            this->m_seeking    = false;
        } else if (event == tsl::elm::TouchEvent::Hold ||
                   event == tsl::elm::TouchEvent::Scroll) {
            constexpr float kFeedbackInterval = 0.05f;
            if (m_seek_feedback_last_pct < 0.f ||
                std::abs(m_seek_percentage - m_seek_feedback_last_pct) >= kFeedbackInterval) {
                triggerNavigationFeedback();
                m_seek_feedback_last_pct = m_seek_percentage;
            }
        }
        return true;
    }

    if (event == tsl::elm::TouchEvent::Touch)
        this->m_touched = this->inBounds(currX, currY);

    if (event == tsl::elm::TouchEvent::Release && this->m_touched) {
        this->m_touched = false;
        if (Element::getInputMode() == tsl::InputMode::Touch) {
            u16 handled = 0;
            std::atomic<bool> *touchSound = &triggerOnSound;
            if (TOUCHED(Repeat))    { touchSound = &((m_repeat + 1) % TuneRepeatMode_Count == TuneRepeatMode_Off ? triggerOffSound : triggerOnSound); ActivateButton(4); handled++; }
            if (TOUCHED(Shuffle))   { touchSound = &(m_shuffle == TuneShuffleMode_Off ? triggerOnSound : triggerOffSound); ActivateButton(0); handled++; }
            if (TOUCHED(PlayState)) { touchSound = &(m_playing ? triggerOffSound : triggerOnSound); ActivateButton(2); handled++; }
            if (TOUCHED(Prev))      { touchSound = &triggerOffSound; ActivateButton(1); handled++; }
            if (TOUCHED(Next))      { touchSound = &triggerOnSound;  ActivateButton(3); handled++; }
            if (handled > 0) {
                this->m_clickAnimationProgress = 0;
                ult::shortTouchAndRelease.store(true, std::memory_order_release);
                triggerFeedbackImpl(triggerRumbleClick, *touchSound);
                return true;
            }
        }
    }

    return false;
}

// ---------------------------------------------------------------------------
// update
// ---------------------------------------------------------------------------
void StatusBar::update() {
    i18n::syncFromConfig();
    /* Drain any queued seek first — tuneSeek must run on the main thread
       (the IPC session is not thread-safe).  NudgeSeek and scrub-commit
       store the target here so the UI never blocks on the IPC call. */
    const u32 pending = m_pending_seek_frame.exchange(UINT32_MAX, std::memory_order_acq_rel);
    if (pending != UINT32_MAX)
        tuneSeek(pending);

    if (R_FAILED(tuneGetStatus(&this->m_playing)))
        this->m_playing = false;

    if (R_SUCCEEDED(tuneGetCurrentQueueItem(path_buffer, FS_MAX_PATH, &this->m_stats))) {
        if (this->m_playing) {
            tuneGetWaveform(this->m_waveform, 256);
        } else {
            std::memset(this->m_waveform, 0, sizeof(this->m_waveform));
        }
        m_no_song_ticks = 0;  // song present — reset debounce
        const size_t length = std::strlen(path_buffer);
        char fullPath[FS_MAX_PATH];
        memcpy(fullPath, path_buffer, length + 1);
        NullLastDot(path_buffer);

        if (m_last_full_path != fullPath) {
            const char *slash    = std::strrchr(path_buffer, '/');
            const char *filename = slash ? (slash + 1) : path_buffer;
            m_song_title_str      = filename;
            m_artist_str          = i18n::t(i18n::Str::UnknownArtist);
            m_text_width          = 0;
            m_artist_width        = 0;
            m_scroll_offset       = 0;
            m_counter             = 0;
            m_artist_scroll_offset = 0;
            m_artist_counter      = 0;
            m_artist_truncated    = false;

            if (loadTrackDetails(fullPath))
                m_last_full_path = fullPath;
        }

        // Always check wallpaper using the freshly-read fullPath so the player
        // page reacts immediately (StatusBar::update() fires every 15 ticks
        // with a direct IPC read, no poll() needed on this path).
        play_ctx::checkWallpaper(fullPath);
    } else {
        // Debounce art teardown to avoid the placeholder flash during the
        // brief gap between tracks where the sysmodule has closed the old
        // source but not yet opened the new one.
        if (!m_last_full_path.empty() && ++m_no_song_ticks >= 10) {
            m_no_song_ticks = 0;
            m_last_full_path.clear();
            m_art_loaded_size = -1;
            std::vector<u8>().swap(m_art_rgba4444);
            m_album_background.reset();
            // Title and artist strings held through the between-track gap;
            // only cleared once we're confident nothing is playing.
            m_song_title_str  = "";
            m_artist_str      = "";
        }
        // Scroll/layout state always reset each else-tick so draw() never
        // inherits a stale offset or truncation flag — these are fast and
        // safe to recalculate from the (possibly held) strings every frame.
        m_text_width           = 0;
        m_artist_width         = 0;
        m_scroll_offset        = 0;
        m_counter              = 0;
        m_artist_scroll_offset = 0;
        m_artist_counter       = 0;
        m_artist_truncated     = false;
        this->m_stats    = {};
        std::memset(m_waveform, 0, sizeof(m_waveform));
    }

    const u32 current = m_stats.sample_rate ? m_stats.current_frame / m_stats.sample_rate : 0;
    const u32 total = m_stats.sample_rate ? m_stats.total_frames / m_stats.sample_rate : 0;
    m_percentage = m_stats.total_frames
        ? std::clamp(float(m_stats.current_frame) / float(m_stats.total_frames), 0.0f, 1.0f)
        : 0.0f;

    /* Don't overwrite current_buffer while the user is touch-dragging —
       onTouch writes it live to track the thumb position. */
    if (!m_seeking)
        std::snprintf(current_buffer, sizeof(current_buffer), "%d:%02d", current / 60, current % 60);
    std::snprintf(total_buffer,   sizeof(total_buffer),   "%d:%02d", total   / 60, total   % 60);
}

// ---------------------------------------------------------------------------
// Track metadata and artwork
// ---------------------------------------------------------------------------
bool StatusBar::loadTrackDetails(const char *fullPath) {
    const s32 sz = artSize(this->getWidth());
    if (m_show_album_art && sz < 2) return false;

    m_art_loaded_size = sz;
    m_art_rgba4444.clear();
    // Release the previous background before allocating JPEG decoder buffers.
    m_album_background.reset();
    m_background_width = 0;
    m_background_height = 0;

    const std::unique_ptr<FILE, decltype(&fclose)> file(fopen(fullPath, "rb"), fclose);
    if (!file) return true;
    FILE *f = file.get();

    u8 magic[4] = {};
    fread(magic, 1, 4, f);

    TrackTags tags;
    if (memcmp(magic, "ID3", 3) == 0 && fseek(f, 0, SEEK_SET) == 0)
        tags = readID3Tags(f, LONG_MAX, m_show_album_art);
    else if (memcmp(magic, "fLaC", 4) == 0)
        tags = readTagsFLAC(f, m_show_album_art);
    else if (memcmp(magic, "RIFF", 4) == 0)
        tags = readTagsWAV(f, m_show_album_art);

    if (!tags.title.empty()) {
        m_song_title_str = std::move(tags.title);
        m_text_width     = 0;
    }
    m_artist_str          = tags.artist.empty() ? i18n::t(i18n::Str::UnknownArtist) : std::move(tags.artist);
    m_artist_width        = 0;
    m_artist_scroll_offset = 0;
    m_artist_counter      = 0;
    m_artist_truncated    = false;

    if (!tags.art.valid() || fseek(f, tags.art.offset, SEEK_SET) != 0) return true;

    /* Detect JPEG (FF D8) vs other formats (PNG etc.).
     * The streaming decoder only works for JPEG — other formats fall
     * through to the regular stbi_load path.                          */
    u8 magic2[2] = {};
    if (tags.art.size < 2 || fread(magic2, 1, 2, f) != 2) return true;
    const bool is_jpeg = (magic2[0] == 0xFF && magic2[1] == 0xD8);

    if (fseek(f, tags.art.offset, SEEK_SET) != 0) return true;
    FileRegion fr{f, tags.art.offset, tags.art.offset + static_cast<long>(tags.art.size)};

    /* Dimension check via stbi_info (reads only the compressed header).
     *
     * Budget rationale (4 MB heap):
     *   JPEG streaming:  peak ≈ iw×ih×1.5 (YCbCr component rasters)
     *                         + iw×3      (one row buffer, negligible)
     *                    → cap at ~1200×1200: 1200²×1.5 ≈ 2.16 MB, fits.
     *   Non-JPEG:        peak ≈ iw×ih×4.5 (component + full RGB output)
     *                    → cap at 640×640: 640²×4.5 ≈ 1.84 MB, fits.  */
    constexpr long kMaxJpegPixels  = 1200L * 1200L;
    constexpr long kMaxOtherPixels =  640L *  640L;
    const     long kMaxPixels      = is_jpeg ? kMaxJpegPixels : kMaxOtherPixels;

    int iw = 0, ih = 0, ich = 0;
    if (!stbi_info_from_callbacks(&k_stbi_cbs, &fr, &iw, &ih, &ich)
        || iw <= 0 || ih <= 0
        || static_cast<long long>(iw) * ih > kMaxPixels) return true;

    /* Re-seek after stbi_info advanced the file pointer. */
    if (fseek(f, tags.art.offset, SEEK_SET) != 0) return true;
    const size_t needed = static_cast<size_t>(sz) * sz * 2;

    if (is_jpeg && sz <= kAccMaxSz) {
        /* ── Streaming JPEG path ──────────────────────────────────────────
         * Peak allocation: iw×ih×1.5 (component rasters) + iw×3 (row buf)
         * The full iw×ih×3 RGB output buffer is never allocated.
         * ArtAccum lives on the stack: vacc is kAccMaxSz×3×4 = 6 KB.    */
        ArtAccum accum{};
        m_art_rgba4444.resize(needed);
        accum.out4444 = m_art_rgba4444.data();
        accum.dst     = sz;
        accum.sw      = iw;
        accum.sh      = ih;
        accum.cur_oy  = 0;

        if (!stream_jpeg(&k_stbi_cbs, &fr, nullptr, nullptr, art_row_cb, &accum)) {
            m_art_rgba4444.clear();
            return true;
        }

        /* Flush the final output row (the callback only flushes on
         * transitions, so the last accumulated row is still pending). */
        flush_accum(accum, sz);

    } else {
        /* ── Fallback: regular stbi_load (non-JPEG or sz > kAccMaxSz) ─── */
        u8 *px = stbi_load_from_callbacks(&k_stbi_cbs, &fr, &iw, &ih, &ich, 3);
        if (!px) return true;
        m_art_rgba4444.resize(needed);
        toRGBA4444_from_RGB(px, iw, ih, sz, m_art_rgba4444.data());
        stbi_image_free(px);
    }

    roundAlbumCorners(m_art_rgba4444.data(), sz);
    return true;
}

// ---------------------------------------------------------------------------

void StatusBar::ActivateButton(int i) {
    m_btn_click_idx      = i;
    m_btn_click_start_ns = ult::nowNs();
    switch (i) {
        case 0: CycleShuffle(); break;
        case 1: Prev();         break;
        case 2: CyclePlay();    break;
        case 3: Next();         break;
        case 4: CycleRepeat();  break;
    }
}

void StatusBar::CycleRepeat() {
    this->m_repeat = static_cast<TuneRepeatMode>((this->m_repeat + 1) % TuneRepeatMode_Count);
    config::set_repeat(this->m_repeat);
    tuneSetRepeatMode(this->m_repeat);
}

void StatusBar::CycleShuffle() {
    this->m_shuffle = static_cast<TuneShuffleMode>((this->m_shuffle + 1) % TuneShuffleMode_Count);
    config::set_shuffle(this->m_shuffle);
    tuneSetShuffleMode(this->m_shuffle);
}

void StatusBar::CyclePlay() {
    if (this->m_playing) tunePause();
    else                 tunePlay();
}

void StatusBar::Prev() {
    /* Spotify-style back behaviour:
     *   - If more than 3 seconds into the track → restart from the beginning.
     *   - If within the first 3 seconds (or no timing info available) → go to
     *     the actual previous track.
     *
     * The seek is queued via m_pending_seek_frame so it runs on the main thread
     * (same pattern as NudgeSeek), keeping libnx IPC thread-safe. */
    if (m_stats.total_frames > 0 && m_stats.sample_rate > 0
        && m_stats.current_frame > m_stats.sample_rate * 3u) {

        /* Seek to frame 0 — restart the current track. */
        m_pending_seek_frame.store(0u, std::memory_order_release);

        /* Update visuals immediately so the scrub thumb and timestamp snap
           to 0:00 on the very next frame without waiting for update(). */
        m_stats.current_frame = 0;
        m_percentage          = 0.0f;
        std::snprintf(current_buffer, sizeof(current_buffer), "0:00");
    } else {
        tunePrev();
    }
}
void StatusBar::Next() { tuneNext(); }

void StatusBar::NudgeSeek(int direction, u32 seconds) {
    if (this->m_stats.total_frames == 0 || this->m_stats.sample_rate == 0) return;

    const u32 step    = this->m_stats.sample_rate * seconds;
    const u32 current = this->m_stats.current_frame;
    const u32 target  = (direction > 0)
        ? std::min(current + step, this->m_stats.total_frames)
        : (current > step ? current - step : 0u);

    /* Queue for the main thread — libnx IPC is not thread-safe.
       update() drains this every tick. */
    m_pending_seek_frame.store(target, std::memory_order_release);

    /* Update visuals immediately so thumb and timestamp move on next frame. */
    this->m_stats.current_frame = target;
    this->m_percentage = float(target) / float(this->m_stats.total_frames);
    if (this->m_stats.sample_rate > 0) {
        const u32 sec = target / this->m_stats.sample_rate;
        std::snprintf(current_buffer, sizeof(current_buffer),
                      "%d:%02d", sec / 60, sec % 60);
    }

    triggerNavigationFeedback();
}

const AlphaSymbol &StatusBar::GetPlaybackSymbol() {
    return this->m_playing ? symbol::pause::symbol : symbol::play::symbol;
}

// ---------------------------------------------------------------------------
// onHeld — called every frame from MainGui::handleInput while a key is held.
// Implements hold-to-repeat for Left/Right on both the button row and seekbar.
// ---------------------------------------------------------------------------
void StatusBar::onHeld(u64 keysHeld) {
    m_r_held = (keysHeld & KEY_R) != 0;
    g_player_r_held.store(m_r_held, std::memory_order_release);

    if (m_r_held) {
        m_hold_start_ns  = 0;
        m_last_repeat_ns = 0;
        if (m_ctrl_scrubbing) {
            m_ctrl_scrubbing = false;
            m_seeking        = false;
        }
        return;
    }

    const bool holdLeft  = (keysHeld & KEY_LEFT)  != 0;
    const bool holdRight = (keysHeld & KEY_RIGHT) != 0;

    if (!holdLeft && !holdRight) {
        /* Key released — commit any in-progress controller scrub. */
        if (m_ctrl_scrubbing) {
            const u32 committed = static_cast<u32>(m_seek_percentage * float(m_stats.total_frames));
            m_pending_seek_frame.store(committed, std::memory_order_release);
            m_percentage              = m_seek_percentage;
            m_stats.current_frame     = committed;
            m_ctrl_scrubbing          = false;
            m_seeking                 = false;

            /* Write current_buffer immediately so draw() never briefly
               shows the pre-scrub time before the next update() tick. */
            if (m_stats.sample_rate > 0) {
                const u32 sec = committed / m_stats.sample_rate;
                std::snprintf(current_buffer, sizeof(current_buffer),
                              "%d:%02d", sec / 60, sec % 60);
            }
        }
        m_hold_start_ns  = 0;
        m_last_repeat_ns = 0;
        return;
    }

    const u64 now = ult::nowNs();

    if (m_hold_start_ns == 0) {
        m_hold_start_ns  = now;
        m_last_repeat_ns = now;
        return;
    }

    /* A tap on a physical button typically lasts 50-80 ms (3-5 frames at 60 fps).
       400 ms is clearly "intentional hold" and will never fire on a quick press. */
    static constexpr u64 HOLD_DELAY_NS  = 400'000'000ULL;  /* 400 ms initial delay       */
    static constexpr u64 BTN_REPEAT_NS  = 100'000'000ULL;  /* 100 ms between button steps */
    static constexpr u64 SEEK_REPEAT_NS =  80'000'000ULL;  /* ~12 ticks/s seek scrub rate */

    if (now - m_hold_start_ns < HOLD_DELAY_NS) return;

    const u64 interval = (m_active_btn == 5) ? SEEK_REPEAT_NS : BTN_REPEAT_NS;
    if (now - m_last_repeat_ns < interval) return;

    m_last_repeat_ns = now;

    if (m_active_btn == 5) {
        /* --- Seekbar hold: preview-only, commit on release --- */
        if (!m_ctrl_scrubbing) {
            /* First repeat tick — initialise the preview from current position. */
            m_seek_percentage        = m_percentage;
            m_ctrl_scrubbing         = true;
            m_seeking                = true;
            m_seek_feedback_last_pct = -1.f;
        }

        if (m_stats.total_frames > 0 && m_stats.sample_rate > 0) {
            /* Accelerating step: starts at 1 s/tick, ramps to 10 s/tick over
               ~4.5 s of active holding.  hold_active_s is measured from the
               moment the initial delay expired, not from the first keypress. */
            const float hold_active_s = float(now - (m_hold_start_ns + HOLD_DELAY_NS)) / 1e9f;
            const float seconds_per_tick = std::min(1.0f + hold_active_s * 2.0f, 10.0f);
            const float step = (float(m_stats.sample_rate) * seconds_per_tick)
                               / float(m_stats.total_frames);
            m_seek_percentage = holdRight
                ? std::min(m_seek_percentage + step, 1.0f)
                : std::max(m_seek_percentage - step, 0.0f);
        }

        /* Fire haptic every 2% of track progress — feels like physical notches,
           scales naturally with both slow precise and fast accelerated scrubbing. */
        static constexpr float kFeedbackInterval = 0.02f;
        if (m_seek_feedback_last_pct < 0.f ||
            std::abs(m_seek_percentage - m_seek_feedback_last_pct) >= kFeedbackInterval) {
            triggerNavigationFeedback();
            m_seek_feedback_last_pct = m_seek_percentage;
        }
    } else {
        /* --- Button row hold: cycle through buttons --- */
        if (holdRight && m_active_btn < 4) {
            m_active_btn++;
            triggerNavigationFeedback();
        } else if (holdLeft && m_active_btn > 0) {
            m_active_btn--;
            triggerNavigationFeedback();
        }
        /* Don't fire page-right during hold. */
    }
}
