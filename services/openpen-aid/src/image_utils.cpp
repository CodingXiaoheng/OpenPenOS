// SPDX-License-Identifier: MIT
#include "openpen_ai/common.h"

#include <cmath>
#include <csetjmp>
#include <jpeglib.h>
#include <png.h>

namespace openpen_ai {

namespace {

bool hasSuffixCaseInsensitive(const std::string &s, const char *suf) {
    size_t sl = strlen(suf);
    if (s.size() < sl) return false;
    for (size_t i = 0; i < sl; ++i) {
        char a = s[s.size() - sl + i];
        char b = suf[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool loadPngRgb(const std::string &path, RgbImage &out) {
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp) return false;

    png_byte sig[8];
    if (fread(sig, 1, 8, fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
        fclose(fp);
        return false;
    }

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) {
        fclose(fp);
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        fclose(fp);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        fclose(fp);
        return false;
    }

    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    int w = static_cast<int>(png_get_image_width(png, info));
    int h = static_cast<int>(png_get_image_height(png, info));
    png_byte colorType = png_get_color_type(png, info);
    png_byte bitDepth = png_get_bit_depth(png, info);

    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) {
        png_destroy_read_struct(&png, &info, nullptr);
        fclose(fp);
        return false;
    }

    if (bitDepth == 16) png_set_strip_16(png);
    if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }

    // Flatten alpha over white background (best for OCR on transparent PNGs)
    png_color_16 whiteBg{};
    whiteBg.red = 255;
    whiteBg.green = 255;
    whiteBg.blue = 255;
    whiteBg.gray = 255;
    if (colorType & PNG_COLOR_MASK_ALPHA) {
        png_set_background(png, &whiteBg, PNG_BACKGROUND_GAMMA_SCREEN, 0, 1.0);
    }

    png_read_update_info(png, info);

    out.width = w;
    out.height = h;
    out.data.resize(static_cast<size_t>(w) * h * 3);

    std::vector<png_bytep> rowPtrs(h);
    for (int y = 0; y < h; ++y) {
        rowPtrs[y] = out.data.data() + static_cast<size_t>(y) * w * 3;
    }
    png_read_image(png, rowPtrs.data());
    png_destroy_read_struct(&png, &info, nullptr);
    fclose(fp);
    return true;
}

struct JpegErrMgr {
    struct jpeg_error_mgr pub;
    jmp_buf setjmpBuf;
};

void jpegErrorExit(j_common_ptr cinfo) {
    auto *err = reinterpret_cast<JpegErrMgr *>(cinfo->err);
    longjmp(err->setjmpBuf, 1);
}

bool loadJpegRgb(const std::string &path, RgbImage &out) {
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp) return false;

    struct jpeg_decompress_struct cinfo{};
    JpegErrMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    if (setjmp(jerr.setjmpBuf)) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    int w = static_cast<int>(cinfo.output_width);
    int h = static_cast<int>(cinfo.output_height);
    int ch = cinfo.output_components;
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || ch != 3) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return false;
    }

    out.width = w;
    out.height = h;
    out.data.resize(static_cast<size_t>(w) * h * 3);
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = out.data.data() + static_cast<size_t>(cinfo.output_scanline) * w * 3;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);
    return true;
}

bool loadNetpbmRgb(const std::string &path, RgbImage &out) {
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp) return false;
    char magic[3] = {0};
    if (fscanf(fp, "%2s", magic) != 1 || ( strcmp(magic, "P5") != 0 && strcmp(magic, "P6") != 0 )) {
        fclose(fp);
        return false;
    }
    auto skipComments = [&]() {
        int c = fgetc(fp);
        while (c != EOF) {
            if (std::isspace(c)) {
                c = fgetc(fp);
            } else if (c == '#') {
                while (c != EOF && c != '\n') c = fgetc(fp);
                c = fgetc(fp);
            } else {
                ungetc(c, fp);
                break;
            }
        }
    };
    skipComments();
    int w = 0, h = 0, maxv = 0;
    if (fscanf(fp, "%d", &w) != 1) { fclose(fp); return false; }
    skipComments();
    if (fscanf(fp, "%d", &h) != 1) { fclose(fp); return false; }
    skipComments();
    if (fscanf(fp, "%d", &maxv) != 1) { fclose(fp); return false; }
    fgetc(fp); // single whitespace byte before raster

    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || maxv <= 0 || maxv > 255) {
        fclose(fp);
        return false;
    }

    out.width = w;
    out.height = h;
    out.data.resize(static_cast<size_t>(w) * h * 3);
    if (strcmp(magic, "P6") == 0) {
        size_t need = static_cast<size_t>(w) * h * 3;
        if (fread(out.data.data(), 1, need, fp) != need) {
            fclose(fp);
            return false;
        }
    } else {
        std::vector<uint8_t> g(static_cast<size_t>(w) * h);
        if (fread(g.data(), 1, g.size(), fp) != g.size()) {
            fclose(fp);
            return false;
        }
        for (size_t i = 0; i < g.size(); ++i) {
            out.data[i * 3 + 0] = g[i];
            out.data[i * 3 + 1] = g[i];
            out.data[i * 3 + 2] = g[i];
        }
    }
    fclose(fp);
    return true;
}

} // namespace

bool loadImageRgb(const std::string &path, RgbImage &out) {
    if (!fileExists(path)) return false;
    if (hasSuffixCaseInsensitive(path, ".png")) {
        if (loadPngRgb(path, out)) return true;
    }
    if (hasSuffixCaseInsensitive(path, ".jpg") || hasSuffixCaseInsensitive(path, ".jpeg")) {
        if (loadJpegRgb(path, out)) return true;
    }
    if (hasSuffixCaseInsensitive(path, ".pgm") || hasSuffixCaseInsensitive(path, ".ppm")) {
        if (loadNetpbmRgb(path, out)) return true;
    }
    // Fallback by sniffing content magic
    if (loadPngRgb(path, out)) return true;
    if (loadJpegRgb(path, out)) return true;
    if (loadNetpbmRgb(path, out)) return true;
    return false;
}

bool saveGrayPng(const std::string &path, const GrayImage &img) {
    if (img.empty()) return false;
    FILE *fp = fopen(path.c_str(), "wb");
    if (!fp) return false;

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) {
        fclose(fp);
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        fclose(fp);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        return false;
    }

    png_init_io(png, fp);
    png_set_IHDR(png, info, img.width, img.height, 8, PNG_COLOR_TYPE_GRAY,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    std::vector<png_const_bytep> rows(img.height);
    for (int y = 0; y < img.height; ++y) {
        rows[y] = img.data.data() + static_cast<size_t>(y) * img.width;
    }
    png_write_image(png, const_cast<png_bytepp>(rows.data()));
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    fclose(fp);
    return true;
}

RgbImage grayToRgb(const GrayImage &g) {
    RgbImage out;
    if (g.empty()) return out;
    out.width = g.width;
    out.height = g.height;
    out.data.resize(static_cast<size_t>(g.width) * g.height * 3);
    const size_t n = static_cast<size_t>(g.width) * g.height;
    for (size_t i = 0; i < n; ++i) {
        uint8_t v = g.data[i];
        out.data[i * 3 + 0] = v;
        out.data[i * 3 + 1] = v;
        out.data[i * 3 + 2] = v;
    }
    return out;
}

GrayImage rgbToGray(const RgbImage &rgb) {
    GrayImage out;
    if (rgb.empty()) return out;
    out.width = rgb.width;
    out.height = rgb.height;
    const size_t n = static_cast<size_t>(rgb.width) * rgb.height;
    out.data.resize(n);
    for (size_t i = 0; i < n; ++i) {
        int r = rgb.data[i * 3 + 0];
        int g = rgb.data[i * 3 + 1];
        int b = rgb.data[i * 3 + 2];
        out.data[i] = static_cast<uint8_t>((77 * r + 150 * g + 29 * b + 128) >> 8);
    }
    return out;
}

RgbImage rotateRgb180(const RgbImage &in) {
    RgbImage out;
    if (in.empty()) return out;
    out.width = in.width;
    out.height = in.height;
    const size_t n = static_cast<size_t>(in.width) * in.height;
    out.data.resize(n * 3);
    for (size_t i = 0; i < n; ++i) {
        size_t j = n - 1 - i;
        out.data[i * 3 + 0] = in.data[j * 3 + 0];
        out.data[i * 3 + 1] = in.data[j * 3 + 1];
        out.data[i * 3 + 2] = in.data[j * 3 + 2];
    }
    return out;
}

GrayImage rotateGray180(const GrayImage &in) {
    GrayImage out;
    if (in.empty()) return out;
    out.width = in.width;
    out.height = in.height;
    const size_t n = static_cast<size_t>(in.width) * in.height;
    out.data.resize(n);
    for (size_t i = 0; i < n; ++i) {
        out.data[i] = in.data[n - 1 - i];
    }
    return out;
}

} // namespace openpen_ai
