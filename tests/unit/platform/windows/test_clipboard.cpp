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
