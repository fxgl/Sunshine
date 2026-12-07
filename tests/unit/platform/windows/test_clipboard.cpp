/**
 * @file tests/unit/platform/windows/test_clipboard.cpp
 * @brief Test src/platform/windows/clipboard.cpp clipboard text and image handling.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <array>
  #include <cstdint>
  #include <cstring>
  #include <string>
  #include <string_view>
  #include <vector>

  // platform includes
  #include <Windows.h>

  // local includes
  #include <src/platform/common.h>
  #include <src/platform/windows/clipboard.h>

namespace {
  /**
   * @brief 1x2 RGBA PNG: an opaque red pixel above a half-transparent blue pixel.
   */
  constexpr std::array<std::uint8_t, 73> RED_OVER_BLUE_PNG {
    0x89,
    0x50,
    0x4E,
    0x47,
    0x0D,
    0x0A,
    0x1A,
    0x0A,
    0x00,
    0x00,
    0x00,
    0x0D,
    0x49,
    0x48,
    0x44,
    0x52,
    0x00,
    0x00,
    0x00,
    0x01,
    0x00,
    0x00,
    0x00,
    0x02,
    0x08,
    0x06,
    0x00,
    0x00,
    0x00,
    0x99,
    0x81,
    0xB6,
    0x27,
    0x00,
    0x00,
    0x00,
    0x10,
    0x49,
    0x44,
    0x41,
    0x54,
    0x78,
    0xDA,
    0x63,
    0xF8,
    0xCF,
    0xC0,
    0x00,
    0x44,
    0x0C,
    0xFF,
    0x1B,
    0x00,
    0x11,
    0x79,
    0x03,
    0x7E,
    0x32,
    0x0E,
    0xB7,
    0x47,
    0x00,
    0x00,
    0x00,
    0x00,
    0x49,
    0x45,
    0x4E,
    0x44,
    0xAE,
    0x42,
    0x60,
    0x82,
  };

  std::string red_over_blue_png() {
    return {reinterpret_cast<const char *>(RED_OVER_BLUE_PNG.data()), RED_OVER_BLUE_PNG.size()};
  }

  /**
   * @brief Pixels of a DIBV5 produced by png_to_dibv5(), in memory order.
   */
  std::vector<std::uint8_t> dib_pixels(const std::vector<std::uint8_t> &dib) {
    return {dib.begin() + sizeof(BITMAPV5HEADER), dib.end()};
  }

  /**
   * @brief Build a bottom-up 24 bpp CF_DIB payload from rows listed top to bottom.
   */
  std::vector<std::uint8_t> make_rgb_dib(int width, const std::vector<std::vector<std::array<std::uint8_t, 3>>> &rows_top_down) {
    const int height = static_cast<int>(rows_top_down.size());
    const std::size_t stride = (static_cast<std::size_t>(width) * 3 + 3) & ~std::size_t {3};

    BITMAPINFOHEADER header {};
    header.biSize = sizeof(header);
    header.biWidth = width;
    header.biHeight = height;
    header.biPlanes = 1;
    header.biBitCount = 24;
    header.biCompression = BI_RGB;
    header.biSizeImage = static_cast<DWORD>(stride * height);

    std::vector<std::uint8_t> dib(sizeof(header) + stride * height);
    std::memcpy(dib.data(), &header, sizeof(header));
    for (int row = 0; row < height; ++row) {
      auto *out = dib.data() + sizeof(header) + static_cast<std::size_t>(height - 1 - row) * stride;
      for (int column = 0; column < width; ++column) {
        const auto &[r, g, b] = rows_top_down[row][column];
        out[column * 3] = b;
        out[column * 3 + 1] = g;
        out[column * 3 + 2] = r;
      }
    }
    return dib;
  }

  /**
   * @brief Bottom-up 2x2 BGRX pixels with an unused fourth byte: blue, white, then red, green.
   */
  const std::vector<std::uint8_t> BLUE_WHITE_RED_GREEN_BGRX {255, 0, 0, 0, 255, 255, 255, 0, 0, 0, 255, 0, 0, 255, 0, 0};

  /**
   * @brief BLUE_WHITE_RED_GREEN_BGRX decoded as opaque BGRA.
   */
  const std::vector<std::uint8_t> BLUE_WHITE_RED_GREEN_BGRA {255, 0, 0, 255, 255, 255, 255, 255, 0, 0, 255, 255, 0, 255, 0, 255};

  /**
   * @brief Build a 32 bpp BI_BITFIELDS CF_DIBV5 payload without an alpha mask.
   *
   * @param width Image width in pixels.
   * @param pixels Bottom-up rows of BGRX pixels in memory order.
   * @param repeat_masks Whether to copy the color masks between the header and the pixels, as Windows does
   * when it synthesizes CF_DIBV5 from CF_BITMAP.
   * @return Packed DIBV5.
   */
  std::vector<std::uint8_t> make_bitfields_dibv5(int width, const std::vector<std::uint8_t> &pixels, bool repeat_masks) {
    BITMAPV5HEADER header {};
    header.bV5Size = sizeof(header);
    header.bV5Width = width;
    header.bV5Height = static_cast<LONG>(pixels.size() / 4 / width);
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5SizeImage = static_cast<DWORD>(pixels.size());
    header.bV5RedMask = 0x00FF0000;
    header.bV5GreenMask = 0x0000FF00;
    header.bV5BlueMask = 0x000000FF;
    header.bV5CSType = 0x73524742;  // LCS_sRGB; the SDK macro is a multi-character literal that -Werror rejects.
    header.bV5Intent = LCS_GM_IMAGES;

    std::vector<std::uint8_t> dib(sizeof(header));
    std::memcpy(dib.data(), &header, sizeof(header));
    if (repeat_masks) {
      const auto *masks = reinterpret_cast<const std::uint8_t *>(&header.bV5RedMask);
      dib.insert(dib.end(), masks, masks + 3 * sizeof(DWORD));
    }
    dib.insert(dib.end(), pixels.begin(), pixels.end());
    return dib;
  }

  /**
   * @brief Convert a DIB to PNG and decode the PNG again.
   *
   * @param dib Packed DIB.
   * @return Bottom-up BGRA pixels of the PNG, or an empty vector when either conversion fails.
   */
  std::vector<std::uint8_t> dib_round_trip_pixels(const std::vector<std::uint8_t> &dib) {
    const auto png = platf::clipboard::dib_to_png(dib, 1024 * 1024);
    if (!png) {
      return {};
    }
    const auto round_trip = platf::clipboard::png_to_dibv5(*png, platf::clipboard::MAX_DIB_SIZE);
    if (!round_trip) {
      return {};
    }
    return dib_pixels(*round_trip);
  }
}  // namespace

TEST(WindowsClipboardPngTest, TrimsBytesAfterIend) {
  auto png = red_over_blue_png();
  const auto original = png;
  png.append(16, '\0');

  const auto trimmed = platf::clipboard::trim_png(png);

  ASSERT_TRUE(trimmed);
  EXPECT_EQ(*trimmed, original);
}

TEST(WindowsClipboardPngTest, RejectsDataThatIsNotACompletePng) {
  const auto png = red_over_blue_png();

  EXPECT_FALSE(platf::clipboard::trim_png("not a png"));
  EXPECT_FALSE(platf::clipboard::trim_png(std::string_view {png}.substr(0, png.size() - 12)));
  EXPECT_FALSE(platf::clipboard::trim_png(std::string_view {png}.substr(0, 20)));
}

TEST(WindowsClipboardPngTest, ReadsPngDimensions) {
  const auto size = platf::clipboard::png_size(red_over_blue_png());

  ASSERT_TRUE(size);
  EXPECT_EQ(size->first, 1u);
  EXPECT_EQ(size->second, 2u);
  EXPECT_FALSE(platf::clipboard::png_size("not a png"));
}

TEST(WindowsClipboardPngTest, ConvertsPngToBottomUpDibv5WithStraightAlpha) {
  const auto dib = platf::clipboard::png_to_dibv5(red_over_blue_png(), platf::clipboard::MAX_DIB_SIZE);

  ASSERT_TRUE(dib);
  ASSERT_EQ(dib->size(), sizeof(BITMAPV5HEADER) + 2 * 4);
  BITMAPV5HEADER header {};
  std::memcpy(&header, dib->data(), sizeof(header));
  EXPECT_EQ(header.bV5Width, 1);
  EXPECT_EQ(header.bV5Height, 2);
  EXPECT_EQ(header.bV5BitCount, 32);
  EXPECT_EQ(header.bV5Compression, static_cast<DWORD>(BI_BITFIELDS));
  EXPECT_EQ(header.bV5AlphaMask, 0xFF000000u);

  // Bottom-up rows: the blue pixel comes first, both stored as straight BGRA.
  const std::vector<std::uint8_t> expected {255, 0, 0, 128, 0, 0, 255, 255};
  EXPECT_EQ(dib_pixels(*dib), expected);
}

TEST(WindowsClipboardPngTest, RejectsDibLargerThanLimit) {
  EXPECT_FALSE(platf::clipboard::png_to_dibv5(red_over_blue_png(), sizeof(BITMAPV5HEADER) + 7));
  EXPECT_TRUE(platf::clipboard::png_to_dibv5(red_over_blue_png(), sizeof(BITMAPV5HEADER) + 8));
}

TEST(WindowsClipboardPngTest, RejectsInvalidPng) {
  EXPECT_FALSE(platf::clipboard::png_to_dibv5("not a png", platf::clipboard::MAX_DIB_SIZE));
}

TEST(WindowsClipboardDibTest, ConvertsBottomUpDibToPng) {
  const auto dib = make_rgb_dib(2, {
                                     {{{255, 0, 0}}, {{0, 255, 0}}},
                                     {{{0, 0, 255}}, {{255, 255, 255}}},
                                   });

  const auto png = platf::clipboard::dib_to_png(dib, 1024 * 1024);

  ASSERT_TRUE(png);
  const auto size = platf::clipboard::png_size(*png);
  ASSERT_TRUE(size);
  EXPECT_EQ(size->first, 2u);
  EXPECT_EQ(size->second, 2u);

  // Round-trip through a DIBV5 to compare pixels; rows are bottom-up there too.
  const auto round_trip = platf::clipboard::png_to_dibv5(*png, platf::clipboard::MAX_DIB_SIZE);
  ASSERT_TRUE(round_trip);
  const std::vector<std::uint8_t> expected {
    255,
    0,
    0,
    255,
    255,
    255,
    255,
    255,  // bottom row: blue, white
    0,
    0,
    255,
    255,
    0,
    255,
    0,
    255,  // top row: red, green
  };
  EXPECT_EQ(dib_pixels(*round_trip), expected);
}

TEST(WindowsClipboardDibTest, RejectsMalformedDib) {
  EXPECT_FALSE(platf::clipboard::dib_to_png({}, 1024));

  auto dib = make_rgb_dib(1, {{{{1, 2, 3}}}});
  dib.resize(sizeof(BITMAPINFOHEADER));
  EXPECT_FALSE(platf::clipboard::dib_to_png(dib, 1024));
}

TEST(WindowsClipboardDibTest, RejectsPngLargerThanLimit) {
  const auto dib = make_rgb_dib(1, {{{{1, 2, 3}}}});

  EXPECT_FALSE(platf::clipboard::dib_to_png(dib, 8));
}

TEST(WindowsClipboardDibTest, SkipsColorMasksRepeatedAfterV5Header) {
  const auto dib = make_bitfields_dibv5(2, BLUE_WHITE_RED_GREEN_BGRX, true);

  EXPECT_EQ(dib_round_trip_pixels(dib), BLUE_WHITE_RED_GREEN_BGRA);
}

TEST(WindowsClipboardDibTest, ReadsV5PixelsThatMatchTheColorMasks) {
  // Red, green and blue pixels have the same bytes as the masks, but leave no room for a mask copy.
  const std::vector<std::uint8_t> pixels {0, 0, 255, 0, 0, 255, 0, 0, 255, 0, 0, 0, 255, 255, 255, 0};
  const std::vector<std::uint8_t> expected {0, 0, 255, 255, 0, 255, 0, 255, 255, 0, 0, 255, 255, 255, 255, 255};

  EXPECT_EQ(dib_round_trip_pixels(make_bitfields_dibv5(2, pixels, false)), expected);
}

TEST(WindowsClipboardDibTest, IgnoresUnusedBytesAfterV5Pixels) {
  // Clipboard memory blocks can be larger than the bitmap an application wrote into them.
  auto dib = make_bitfields_dibv5(2, BLUE_WHITE_RED_GREEN_BGRX, false);
  dib.resize(dib.size() + 3 * sizeof(DWORD));

  EXPECT_EQ(dib_round_trip_pixels(dib), BLUE_WHITE_RED_GREEN_BGRA);
}

/**
 * @brief Exercise the real clipboard; skipped where the test process has no clipboard access.
 */
class WindowsClipboardRoundTripTest: public BaseTest {
protected:
  void SetUp() override {
    BaseTest::SetUp();
    if (!platf::set_clipboard_text("sunshine clipboard probe")) {
      GTEST_SKIP() << "Clipboard is not available to this process";
    }
  }
};

TEST_F(WindowsClipboardRoundTripTest, RoundTripsUnicodeText) {
  const std::string text = "Привет, 世界 🙂\r\nline two";

  ASSERT_TRUE(platf::set_clipboard_text(text));
  const auto read = platf::get_clipboard_text();

  ASSERT_TRUE(read);
  EXPECT_EQ(*read, text);
}

TEST_F(WindowsClipboardRoundTripTest, PublishesPngAndBitmapFormats) {
  const auto before = platf::clipboard_change_count();

  ASSERT_TRUE(platf::set_clipboard_image_png(red_over_blue_png()));

  EXPECT_NE(platf::clipboard_change_count(), before);
  ASSERT_TRUE(OpenClipboard(nullptr));
  EXPECT_TRUE(IsClipboardFormatAvailable(RegisterClipboardFormatW(L"PNG")));
  EXPECT_TRUE(IsClipboardFormatAvailable(CF_DIBV5));
  EXPECT_TRUE(IsClipboardFormatAvailable(CF_DIB));
  CloseClipboard();

  const auto png = platf::get_clipboard_image_png(LI_CLIPBOARD_IMAGE_MAX_SIZE);
  ASSERT_TRUE(png);
  EXPECT_EQ(*png, red_over_blue_png());
}

TEST_F(WindowsClipboardRoundTripTest, ReadsBitmapOnlyClipboardAsPng) {
  const auto dib = make_rgb_dib(1, {{{{10, 20, 30}}}});
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, dib.size());
  ASSERT_NE(memory, nullptr);
  std::memcpy(GlobalLock(memory), dib.data(), dib.size());
  GlobalUnlock(memory);
  ASSERT_TRUE(OpenClipboard(nullptr));
  EmptyClipboard();
  ASSERT_NE(SetClipboardData(CF_DIB, memory), nullptr);
  CloseClipboard();

  const auto png = platf::get_clipboard_image_png(LI_CLIPBOARD_IMAGE_MAX_SIZE);

  ASSERT_TRUE(png);
  const auto size = platf::clipboard::png_size(*png);
  ASSERT_TRUE(size);
  EXPECT_EQ(size->first, 1u);
  EXPECT_EQ(size->second, 1u);
}

TEST_F(WindowsClipboardRoundTripTest, RejectsInvalidImageWithoutTouchingClipboard) {
  ASSERT_TRUE(platf::set_clipboard_text("keep me"));

  EXPECT_FALSE(platf::set_clipboard_image_png("not a png"));

  EXPECT_EQ(platf::get_clipboard_text(), "keep me");
}
#endif
