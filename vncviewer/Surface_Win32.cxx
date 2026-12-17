/* Copyright 2016 Pierre Ossman for Cendio AB
 * 
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 * 
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <assert.h>

#include <stdint.h>

#include <algorithm>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

#include <pixman.h>

#include <FL/Fl_RGB_Image.H>
#include <FL/x.H>

#include <core/Exception.h>

#include "Surface.h"

void Surface::clear(unsigned char r, unsigned char g, unsigned char b, unsigned char a)
{
  RGBQUAD* out;
  int x, y;

  r = (unsigned)r * a / 255;
  g = (unsigned)g * a / 255;
  b = (unsigned)b * a / 255;

  out = data;
  for (y = 0;y < width();y++) {
    for (x = 0;x < height();x++) {
      out->rgbRed = r;
      out->rgbGreen = g;
      out->rgbBlue = b;
      out->rgbReserved = a;
      out++;
    }
  }
}

void Surface::draw(int src_x, int src_y, int dst_x, int dst_y,
                   int dst_w, int dst_h)
{
  HDC dc;

  dc = CreateCompatibleDC(fl_gc);
  if (!dc)
    throw core::win32_error("CreateCompatibleDC", GetLastError());

  if (!SelectObject(dc, bitmap))
    throw core::win32_error("SelectObject", GetLastError());

  if (!BitBlt(fl_gc, dst_x, dst_y, dst_w, dst_h,
              dc, src_x, src_y, SRCCOPY)) {
    // If the desktop we're rendering to is inactive (like when the screen
    // is locked or the UAC is active), then GDI calls will randomly fail.
    // This is completely undocumented so we have no idea how best to deal
    // with it. For now, we've only seen this error and for this function
    // so only ignore this combination.
    if (GetLastError() != ERROR_INVALID_HANDLE)
      throw core::win32_error("BitBlt", GetLastError());
  }

  DeleteDC(dc);
}

void Surface::draw(Surface* dst, int src_x, int src_y,
                   int dst_x, int dst_y, int dst_w, int dst_h)
{
  HDC origdc, dstdc;

  dstdc = CreateCompatibleDC(nullptr);
  if (!dstdc)
    throw core::win32_error("CreateCompatibleDC", GetLastError());

  if (!SelectObject(dstdc, dst->bitmap))
    throw core::win32_error("SelectObject", GetLastError());

  origdc = fl_gc;
  fl_gc = dstdc;
  draw(src_x, src_y, dst_x, dst_y, dst_w, dst_h);
  fl_gc = origdc;

  DeleteDC(dstdc);
}

// Which source pixels a scaled pixel covers, in 1/256ths of a pixel
static void source_span(int pos, int size, int scaled_size,
                        int* start, int* end)
{
  *start = (int64_t)pos * size * 256 / scaled_size;
  *end = (int64_t)(pos + 1) * size * 256 / scaled_size;
  // Can only happen when something is also scaled up
  if (*end <= *start)
    *end = *start + 1;
}

static inline int span_weight(int pixel, int start, int end)
{
  return std::min(end, (pixel + 1) * 256) - std::max(start, pixel * 256);
}

// Scales down by averaging all source pixels that each scaled pixel
// covers. Each pixel is computed purely from its absolute position, so
// the result is the same no matter how the updates are divided.
static void shrink(const uint8_t* src, int src_w, int src_h,
                   uint8_t* dst, int dst_stride,
                   int scaled_w, int scaled_h,
                   int x, int y, int w, int h)
{
  int first, last, dummy;

  source_span(x, src_w, scaled_w, &first, &dummy);
  source_span(x + w - 1, src_w, scaled_w, &dummy, &last);
  first = first / 256;
  last = (last + 255) / 256;

  const int count = (last - first) * 4;
  std::vector<uint32_t> sums(count);

  std::vector<int> spans(w * 2);
  for (int dx = 0; dx < w; dx++)
    source_span(x + dx, src_w, scaled_w, &spans[dx * 2], &spans[dx * 2 + 1]);

  for (int dy = 0; dy < h; dy++) {
    int start_y, end_y;
    uint32_t* acc = sums.data();
    uint8_t* out = dst + (size_t)dy * dst_stride;

    source_span(y + dy, src_h, scaled_h, &start_y, &end_y);

    // This cannot overflow as the weights add up to at most
    // 256 * 16384, which is the largest framebuffer we support
    std::fill(sums.begin(), sums.end(), 0);
    for (int sy = start_y / 256; sy * 256 < end_y; sy++) {
      const uint8_t* in = src + ((size_t)sy * src_w + first) * 4;
      // 16 bits is always enough for this product, and much faster
      const uint16_t weight = span_weight(sy, start_y, end_y);
      for (int i = 0; i < count; i++)
        acc[i] += (uint16_t)(in[i] * weight);
    }

    for (int dx = 0; dx < w; dx++) {
      const int start_x = spans[dx * 2];
      const int end_x = spans[dx * 2 + 1];
      const double scale = 1.0 / ((double)(end_x - start_x) *
                                  (end_y - start_y));
      uint64_t b, g, r;

      b = g = r = 0;
      for (int sx = start_x / 256; sx * 256 < end_x; sx++) {
        const uint32_t* in = &acc[(sx - first) * 4];
        const uint64_t weight = span_weight(sx, start_x, end_x);
        b += in[0] * weight;
        g += in[1] * weight;
        r += in[2] * weight;
      }

      *out++ = (int)((int64_t)b * scale + 0.5);
      *out++ = (int)((int64_t)g * scale + 0.5);
      *out++ = (int)((int64_t)r * scale + 0.5);
      *out++ = 0;
    }
  }
}

// Same as above, but divides large areas between multiple CPU cores
static void shrink_threaded(const uint8_t* src, int src_w, int src_h,
                            uint8_t* dst, int dst_stride,
                            int scaled_w, int scaled_h,
                            int x, int y, int w, int h)
{
  std::vector<std::thread> threads;
  double pixels;
  int parts, done;

  pixels = (double)w * src_w / scaled_w * h * src_h / scaled_h;
  parts = std::min(4, (int)std::thread::hardware_concurrency());
  parts = std::min(parts, (int)std::min(pixels / 500000, 4.0));
  parts = std::max(1, std::min(parts, h));

  threads.reserve(parts);

  done = 0;
  for (int i = 1; i < parts; i++) {
    const int next = h * i / parts;
    try {
      threads.emplace_back(shrink, src, src_w, src_h,
                           dst + (size_t)done * dst_stride, dst_stride,
                           scaled_w, scaled_h, x, y + done, w, next - done);
    } catch (std::system_error&) {
      // Out of threads, so do the rest ourselves
      break;
    }
    done = next;
  }

  shrink(src, src_w, src_h, dst + (size_t)done * dst_stride, dst_stride,
         scaled_w, scaled_h, x, y + done, w, h - done);

  for (std::thread& thread : threads)
    thread.join();
}

void Surface::drawScaled(int scaled_w, int scaled_h,
                         int src_x, int src_y, int dst_x, int dst_y,
                         int dst_w, int dst_h)
{
  Surface scaled(dst_w, dst_h);

  drawScaled(&scaled, scaled_w, scaled_h, src_x, src_y,
             0, 0, dst_w, dst_h);
  scaled.draw(0, 0, dst_x, dst_y, dst_w, dst_h);
}

void Surface::drawScaled(Surface* dst, int scaled_w, int scaled_h,
                         int src_x, int src_y, int dst_x, int dst_y,
                         int dst_w, int dst_h)
{
  // GDI's own scaling is either ugly or cannot consistently redraw just
  // a part of the image, so let pixman work directly on the bitmaps

  pixman_image_t *srcimg, *dstimg;
  pixman_fixed_t scale_x, scale_y;
  pixman_transform_t transform;

  scale_x = pixman_double_to_fixed((double)width() / scaled_w);
  scale_y = pixman_double_to_fixed((double)height() / scaled_h);

  // Make sure GDI isn't still working on the bitmaps
  GdiFlush();

  // Bilinear only considers 2x2 pixels, so we need something else to
  // avoid losing details once we shrink things more than that. Pixman
  // can do this as well, but is far too slow at it.
  if ((width() > scaled_w * 2) || (height() > scaled_h * 2)) {
    shrink_threaded((const uint8_t*)data, width(), height(),
                    (uint8_t*)(dst->data +
                               (size_t)dst_y * dst->width() + dst_x),
                    dst->width() * 4, scaled_w, scaled_h,
                    src_x, src_y, dst_w, dst_h);
    return;
  }

  srcimg = pixman_image_create_bits(PIXMAN_x8r8g8b8, width(), height(),
                                    (uint32_t*)data, width() * 4);
  if (srcimg == nullptr)
    throw std::runtime_error("pixman_image_create_bits");
  dstimg = pixman_image_create_bits(PIXMAN_x8r8g8b8,
                                    dst->width(), dst->height(),
                                    (uint32_t*)dst->data,
                                    dst->width() * 4);
  if (dstimg == nullptr) {
    pixman_image_unref(srcimg);
    throw std::runtime_error("pixman_image_create_bits");
  }

  pixman_transform_init_scale(&transform, scale_x, scale_y);
  pixman_image_set_transform(srcimg, &transform);
  pixman_image_set_repeat(srcimg, PIXMAN_REPEAT_PAD);

  pixman_image_set_filter(srcimg, PIXMAN_FILTER_BILINEAR, nullptr, 0);

  pixman_image_composite32(PIXMAN_OP_SRC, srcimg, nullptr, dstimg,
                           src_x, src_y, 0, 0, dst_x, dst_y,
                           dst_w, dst_h);

  pixman_image_unref(srcimg);
  pixman_image_unref(dstimg);
}

void Surface::blend(int /*src_x*/, int /*src_y*/,
                    int /*dst_x*/, int /*dst_y*/,
                    int /*dst_w*/, int /*dst_h*/,
                    int /*a*/)
{
  // Compositing doesn't work properly for window DC:s
  assert(false);
}

void Surface::blend(Surface* dst, int src_x, int src_y,
                    int dst_x, int dst_y, int dst_w, int dst_h, int a)
{
  HDC dstdc, srcdc;
  BLENDFUNCTION blend;

  dstdc = CreateCompatibleDC(nullptr);
  if (!dstdc)
    throw core::win32_error("CreateCompatibleDC", GetLastError());
  srcdc = CreateCompatibleDC(nullptr);
  if (!srcdc)
    throw core::win32_error("CreateCompatibleDC", GetLastError());

  if (!SelectObject(dstdc, dst->bitmap))
    throw core::win32_error("SelectObject", GetLastError());
  if (!SelectObject(srcdc, bitmap))
    throw core::win32_error("SelectObject", GetLastError());

  blend.BlendOp = AC_SRC_OVER;
  blend.BlendFlags = 0;
  blend.SourceConstantAlpha = a;
  blend.AlphaFormat = AC_SRC_ALPHA;

  if (!AlphaBlend(dstdc, dst_x, dst_y, dst_w, dst_h,
                  srcdc, src_x, src_y, dst_w, dst_h, blend)) {
    // If the desktop we're rendering to is inactive (like when the screen
    // is locked or the UAC is active), then GDI calls will randomly fail.
    // This is completely undocumented so we have no idea how best to deal
    // with it. For now, we've only seen this error and for this function
    // so only ignore this combination.
    if (GetLastError() != ERROR_INVALID_HANDLE)
      throw core::win32_error("BitBlt", GetLastError());
  }

  DeleteDC(srcdc);
  DeleteDC(dstdc);
}

void Surface::alloc()
{
  BITMAPINFOHEADER bih;

  memset(&bih, 0, sizeof(bih));

  bih.biSize         = sizeof(BITMAPINFOHEADER);
  bih.biBitCount     = 32;
  bih.biPlanes       = 1;
  bih.biWidth        = width();
  bih.biHeight       = -height(); // Negative to get top-down
  bih.biCompression  = BI_RGB;

  bitmap = CreateDIBSection(nullptr, (BITMAPINFO*)&bih,
                            DIB_RGB_COLORS, (void**)&data, nullptr, 0);
  if (!bitmap)
    throw core::win32_error("CreateDIBSection", GetLastError());
}

void Surface::dealloc()
{
  DeleteObject(bitmap);
}

void Surface::update(const Fl_RGB_Image* image)
{
  const unsigned char* in;
  RGBQUAD* out;
  int x, y;

  assert(image->w() == width());
  assert(image->h() == height());

  // Convert data and pre-multiply alpha
  in = (const unsigned char*)image->data()[0];
  out = data;
  for (y = 0;y < image->w();y++) {
    for (x = 0;x < image->h();x++) {
      switch (image->d()) {
      case 1:
        out->rgbBlue = in[0];
        out->rgbGreen = in[0];
        out->rgbRed = in[0];
        out->rgbReserved = 0xff;
        break;
      case 2:
        out->rgbBlue = (unsigned)in[0] * in[1] / 255;
        out->rgbGreen = (unsigned)in[0] * in[1] / 255;
        out->rgbRed = (unsigned)in[0] * in[1] / 255;
        out->rgbReserved = in[1];
        break;
      case 3:
        out->rgbBlue = in[2];
        out->rgbGreen = in[1];
        out->rgbRed = in[0];
        out->rgbReserved = 0xff;
        break;
      case 4:
        out->rgbBlue = (unsigned)in[2] * in[3] / 255;
        out->rgbGreen = (unsigned)in[1] * in[3] / 255;
        out->rgbRed = (unsigned)in[0] * in[3] / 255;
        out->rgbReserved = in[3];
        break;
      }
      in += image->d();
      out++;
    }
    if (image->ld() != 0)
      in += image->ld() - image->w() * image->d();
  }
}

