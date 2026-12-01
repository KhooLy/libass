/*
 * Copyright (C) 2015 Vabishchevich Nikolay <vabnick@gmail.com>
 *
 * This file is part of libass.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "config.h"
#include "ass_compat.h"

#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "ass_utils.h"
#include "ass_bitmap.h"


/*
 * Cascade Blur Algorithm
 *
 * The main idea is simple: to approximate a gaussian blur with large radius,
 * you can scale down, apply a filter with a relatively small pattern, then scale back up.
 *
 * To achieve the desired precision, scaling should be done with sufficiently smooth kernel.
 * Experiments show that downscaling of factor 2 with kernel [1, 5, 10, 10, 5, 1] and
 * corresponding upscaling are enough for 8-bit precision.
 *
 * Here we use generic filters with 5 different kernel widths (9 to 17-tap).
 * Kernel coefficients of that filter are obtained from the solution of the least-squares problem
 * for the Fourier transform of the resulting kernel.
 */

static void calc_gauss(double *res, int n, double r2)
{
    double alpha = 0.5 / r2;
    double mul = exp(-alpha), mul2 = mul * mul;
    double cur = sqrt(alpha / ASS_PI);

    res[0] = cur;
    cur *= mul;
    res[1] = cur;
    for (int i = 2; i < n; i++) {
        mul *= mul2;
        cur *= mul;
        res[i] = cur;
    }
}

static void coeff_filter(double *coeff, int n, const double kernel[4])
{
    double prev1 = coeff[1], prev2 = coeff[2], prev3 = coeff[3];
    for (int i = 0; i < n; i++) {
        double res = coeff[i + 0]  * kernel[0] +
            (prev1 + coeff[i + 1]) * kernel[1] +
            (prev2 + coeff[i + 2]) * kernel[2] +
            (prev3 + coeff[i + 3]) * kernel[3];
        prev3 = prev2;
        prev2 = prev1;
        prev1 = coeff[i];
        coeff[i] = res;
    }
}

static void calc_matrix(double mat[][8], const double *mat_freq, int n)
{
    for (int i = 0; i < n; i++) {
        mat[i][i] = mat_freq[2 * i + 2] + 3 * mat_freq[0] - 4 * mat_freq[i + 1];
        for (int j = i + 1; j < n; j++)
            mat[i][j] = mat[j][i] = mat_freq[i + j + 2] + mat_freq[j - i] +
                2 * (mat_freq[0] - mat_freq[i + 1] - mat_freq[j + 1]);
    }

    // invert transpose
    for (int k = 0; k < n; k++) {
        double z = 1 / mat[k][k];
        mat[k][k] = 1;
        for (int i = 0; i < n; i++) {
            if (i == k)
                continue;

            double mul = mat[i][k] * z;
            mat[i][k] = 0;
            for (int j = 0; j < n; j++)
                mat[i][j] -= mat[k][j] * mul;
        }
        for (int j = 0; j < n; j++)
            mat[k][j] *= z;
    }
}

/**
 * \brief Solve least squares problem for kernel of the main filter
 * \param mu out: output coefficients
 * \param n in: filter kernel radius
 * \param r2 in: desired standard deviation squared
 * \param mul in: scale multiplier
 */
static void calc_coeff(double mu[], int n, double r2, double mul)
{
    assert(n > 0 && n <= 8);

    const double w = 12096;
    double kernel[] = {
        ((( + 3280 / w) * mul + 1092 / w) * mul + 2520 / w) * mul + 5204 / w,
        ((( - 2460 / w) * mul -  273 / w) * mul -  210 / w) * mul + 2943 / w,
        ((( +  984 / w) * mul -  546 / w) * mul -  924 / w) * mul +  486 / w,
        ((( -  164 / w) * mul +  273 / w) * mul -  126 / w) * mul +   17 / w,
    };

    double mat_freq[17] = { kernel[0], kernel[1], kernel[2], kernel[3] };
    coeff_filter(mat_freq, 7, kernel);

    double vec_freq[12];
    calc_gauss(vec_freq, n + 4, r2 * mul);
    coeff_filter(vec_freq, n + 1, kernel);

    double mat[8][8];
    calc_matrix(mat, mat_freq, n);

    double vec[8];
    for (int i = 0; i < n; i++)
        vec[i] = mat_freq[0] - mat_freq[i + 1] - vec_freq[0] + vec_freq[i + 1];

    for (int i = 0; i < n; i++) {
        double res = 0;
        for (int j = 0; j < n; j++)
            res += mat[i][j] * vec[j];
        mu[i] = FFMAX(0, res);
    }
}

typedef struct {
    int level, radius;
    int16_t coeff[8];
} BlurMethod;

static void find_best_method(BlurMethod *blur, double r2)
{
    double mu[8];
    if (r2 < 0.5) {
        blur->level = 0;
        blur->radius = 4;
        mu[1] = 0.085 * r2 * r2 * r2;
        mu[0] = 0.5 * r2 - 4 * mu[1];
        mu[2] = mu[3] = 0;
    } else {
        double frac = frexp(sqrt(0.11569 * r2 + 0.20591047), &blur->level);
        double mul = pow(0.25, blur->level);
        blur->radius = 8 - (int) ((10.1525 + 0.8335 * mul) * (1 - frac));
        blur->radius = FFMAX(blur->radius, 4);
        calc_coeff(mu, blur->radius, r2, mul);
    }
    for (int i = 0; i < blur->radius; i++)
        blur->coeff[i] = (int) (0x10000 * mu[i] + 0.5);
}

#define BLOCK_W 64
#define BLOCK_H 64
#define MIN_SPARSE_AREA (128 * 128)
#define MAX_REACH 32

enum { BLOCK_EMPTY, BLOCK_SOLID, BLOCK_EDGE };

typedef struct {
    int level, shift, reach, align, size;
} BlurAxis;

static BlurAxis blur_axis(const BlurMethod *blur, int size)
{
    BlurAxis axis;
    axis.level = blur->level;
    axis.shift = ((blur->radius + 4) << blur->level) - 4;
    axis.reach = blur->level ? (blur->radius + 5) << blur->level : blur->radius;
    axis.align = FFMAX(2, 1 << blur->level);
    int offset = ((2 * blur->radius + 9) << blur->level) - 5;
    axis.size = ((size + offset) & ~((1 << blur->level) - 1)) - 4;
    return axis;
}

static int16_t *blur_stripes(const BitmapEngine *engine, int16_t *tmp, size_t size,
                             const uint8_t *src, ptrdiff_t stride, uint32_t w, uint32_t h,
                             const BlurMethod *blur_x, const BlurMethod *blur_y)
{
    engine->stripe_unpack(tmp, src, stride, w, h);
    int16_t *buf[2] = {tmp, tmp + size};
    int index = 0;

    for (int i = 0; i < blur_y->level; i++) {
        engine->shrink_vert(buf[index ^ 1], buf[index], w, h);
        h = (h + 5) >> 1;
        index ^= 1;
    }
    for (int i = 0; i < blur_x->level; i++) {
        engine->shrink_horz(buf[index ^ 1], buf[index], w, h);
        w = (w + 5) >> 1;
        index ^= 1;
    }
    assert(blur_x->radius >= 4 && blur_x->radius <= 8);
    engine->blur_horz[blur_x->radius - 4](buf[index ^ 1], buf[index], w, h, blur_x->coeff);
    w += 2 * blur_x->radius;
    index ^= 1;
    assert(blur_y->radius >= 4 && blur_y->radius <= 8);
    engine->blur_vert[blur_y->radius - 4](buf[index ^ 1], buf[index], w, h, blur_y->coeff);
    h += 2 * blur_y->radius;
    index ^= 1;
    for (int i = 0; i < blur_x->level; i++) {
        engine->expand_horz(buf[index ^ 1], buf[index], w, h);
        w = 2 * w + 4;
        index ^= 1;
    }
    for (int i = 0; i < blur_y->level; i++) {
        engine->expand_vert(buf[index ^ 1], buf[index], w, h);
        h = 2 * h + 4;
        index ^= 1;
    }

    return buf[index];
}

static size_t stripes_size(const BitmapEngine *engine, uint32_t w, uint32_t h)
{
    const int stripe_width = 1 << (engine->align_order - 1);
    uint64_t size = (((uint64_t) w + stripe_width - 1) & ~(stripe_width - 1)) * h;
    return size > INT_MAX / 4 ? 0 : size;
}

static int16_t *alloc_stripes(const BitmapEngine *engine, size_t size)
{
    const int stripe_width = 1 << (engine->align_order - 1);
    return size ? ass_aligned_alloc(2 * stripe_width, 4 * size, false) : NULL;
}

static bool blur_full(const BitmapEngine *engine, Bitmap *bm,
                      const BlurMethod *blur_x, const BlurMethod *blur_y)
{
    BlurAxis ax = blur_axis(blur_x, bm->w);
    BlurAxis ay = blur_axis(blur_y, bm->h);
    size_t size = stripes_size(engine, ax.size, ay.size);
    int16_t *tmp = alloc_stripes(engine, size);
    if (!tmp)
        return false;

    int16_t *res = blur_stripes(engine, tmp, size, bm->buffer, bm->stride,
                                bm->w, bm->h, blur_x, blur_y);
    if (!ass_realloc_bitmap(engine, bm, ax.size, ay.size)) {
        ass_aligned_free(tmp);
        return false;
    }
    bm->left -= ax.shift;
    bm->top  -= ay.shift;

    engine->stripe_pack(bm->buffer, bm->stride, res, ax.size, ay.size);
    ass_aligned_free(tmp);
    return true;
}

static int block_kind(const Bitmap *bm, int x0, int x1, int y0, int y1)
{
    bool outside = x0 < 0 || y0 < 0 || x1 > bm->w || y1 > bm->h;
    x0 = FFMAX(x0, 0);
    y0 = FFMAX(y0, 0);
    x1 = FFMIN(x1, bm->w);
    y1 = FFMIN(y1, bm->h);
    if (x0 >= x1 || y0 >= y1)
        return BLOCK_EMPTY;

    const uint8_t *row = bm->buffer + y0 * bm->stride;
    uint8_t value = row[x0];
    if (value != 0 && (value != 255 || outside))
        return BLOCK_EDGE;
    for (int y = y0; y < y1; y++, row += bm->stride) {
        uint8_t diff = 0;
        for (int x = x0; x < x1; x++)
            diff |= row[x] ^ value;
        if (diff)
            return BLOCK_EDGE;
    }
    return value ? BLOCK_SOLID : BLOCK_EMPTY;
}

typedef struct {
    int16_t *tmp;
    Bitmap out;
    size_t size;
} Scratch;

static bool blur_region(const BitmapEngine *engine, Bitmap *dst, Scratch *scratch,
                        const Bitmap *src,
                        const BlurMethod *blur_x, const BlurMethod *blur_y,
                        const BlurAxis *ax, const BlurAxis *ay,
                        int x0, int x1, int y0, int y1)
{
    int align = 1 << engine->align_order;
    int left = FFMAX(x0 - ax->shift - ax->reach, 0) & ~(align - 1);
    int top  = FFMAX(y0 - ay->shift - ay->reach, 0) & ~(ay->align - 1);
    int right  = FFMIN(ass_align(align, x1 - ax->shift + ax->reach), src->w);
    int bottom = FFMIN(y1 - ay->shift + ay->reach, src->h);

    int w = blur_axis(blur_x, right - left).size;
    int h = blur_axis(blur_y, bottom - top).size;
    size_t size = stripes_size(engine, w, h);
    if (!size)
        return false;
    if (size > scratch->size) {
        ass_aligned_free(scratch->tmp);
        scratch->tmp = alloc_stripes(engine, size);
        scratch->size = scratch->tmp ? size : 0;
        if (!scratch->tmp)
            return false;
    }
    if (ass_align(align, w) > scratch->out.stride || h > scratch->out.h) {
        int sw = FFMAX(w, scratch->out.w), sh = FFMAX(h, scratch->out.h);
        ass_free_bitmap(&scratch->out);
        scratch->out = (Bitmap) {0};
        if (!ass_alloc_bitmap(engine, &scratch->out, sw, sh, false))
            return false;
    }

    int16_t *res = blur_stripes(engine, scratch->tmp, size,
                                src->buffer + top * src->stride + left, src->stride,
                                right - left, bottom - top, blur_x, blur_y);
    engine->stripe_pack(scratch->out.buffer, scratch->out.stride, res, w, h);

    assert(x1 - left <= w && y1 - top <= h);
    for (int y = y0; y < y1; y++)
        memcpy(dst->buffer + y * dst->stride + x0,
               scratch->out.buffer + (y - top) * scratch->out.stride + x0 - left,
               x1 - x0);
    return true;
}

static bool blur_sparse(const BitmapEngine *engine, Bitmap *bm,
                        const BlurMethod *blur_x, const BlurMethod *blur_y)
{
    BlurAxis ax = blur_axis(blur_x, bm->w);
    BlurAxis ay = blur_axis(blur_y, bm->h);
    if ((int64_t) bm->w * bm->h < MIN_SPARSE_AREA ||
        ax.reach > MAX_REACH || ay.reach > MAX_REACH)
        return false;

    int cols = (ax.size + BLOCK_W - 1) / BLOCK_W;
    int rows = (ay.size + BLOCK_H - 1) / BLOCK_H;
    uint8_t *kind = malloc((size_t) cols * rows);
    if (!kind)
        return false;

    int64_t edges = 0;
    for (int j = 0; j < rows; j++) {
        int y0 = j * BLOCK_H - ay.shift - ay.reach;
        int y1 = FFMIN((j + 1) * BLOCK_H, ay.size) - ay.shift + ay.reach;
        for (int i = 0; i < cols; i++) {
            int x0 = i * BLOCK_W - ax.shift - ax.reach;
            int x1 = FFMIN((i + 1) * BLOCK_W, ax.size) - ax.shift + ax.reach;
            kind[j * cols + i] = block_kind(bm, x0, x1, y0, y1);
            edges += kind[j * cols + i] == BLOCK_EDGE;
        }
    }

    Bitmap out = {0};
    Scratch scratch = {0};
    if (5 * edges > 3 * (int64_t) cols * rows ||
        !ass_alloc_bitmap(engine, &out, ax.size, ay.size, false))
        goto fail;

    for (int j = 0; j < rows; j++) {
        int y0 = j * BLOCK_H, y1 = FFMIN(y0 + BLOCK_H, ay.size);
        const uint8_t *line = kind + j * cols;
        for (int i = 0, end; i < cols; i = end) {
            for (end = i + 1; end < cols && line[end] == line[i]; end++);
            int x0 = i * BLOCK_W, x1 = FFMIN(end * BLOCK_W, ax.size);
            if (line[i] == BLOCK_EDGE) {
                if (!blur_region(engine, &out, &scratch, bm, blur_x, blur_y,
                                 &ax, &ay, x0, x1, y0, y1))
                    goto fail;
            } else {
                int value = line[i] == BLOCK_SOLID ? 255 : 0;
                for (int y = y0; y < y1; y++)
                    memset(out.buffer + y * out.stride + x0, value, x1 - x0);
            }
        }
        for (int y = y0; y < y1; y++)
            memset(out.buffer + y * out.stride + ax.size, 0, out.stride - ax.size);
    }

    out.left = bm->left - ax.shift;
    out.top = bm->top - ay.shift;
    ass_free_bitmap(bm);
    *bm = out;
    ass_free_bitmap(&scratch.out);
    ass_aligned_free(scratch.tmp);
    free(kind);
    return true;

fail:
    ass_free_bitmap(&out);
    ass_free_bitmap(&scratch.out);
    ass_aligned_free(scratch.tmp);
    free(kind);
    return false;
}

/**
 * \brief Perform approximate gaussian blur
 * \param r2x in: desired standard deviation along X axis squared
 * \param r2y in: desired standard deviation along Y axis squared
 */
bool ass_gaussian_blur(const BitmapEngine *engine, Bitmap *bm, double r2x, double r2y)
{
    BlurMethod blur_x, blur_y;
    find_best_method(&blur_x, r2x);
    if (r2y == r2x)
        memcpy(&blur_y, &blur_x, sizeof(blur_y));
    else find_best_method(&blur_y, r2y);

    return blur_sparse(engine, bm, &blur_x, &blur_y) ||
           blur_full(engine, bm, &blur_x, &blur_y);
}
