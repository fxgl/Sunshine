/**
 * @file src/platform/windows/clipboard.h
 * @brief Declarations for Windows clipboard image conversion.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace platf::clipboard {
  /**
   * @brief Largest CF_DIBV5 payload published next to a PNG; larger images are published as PNG only.
   */
  constexpr std::size_t MAX_DIB_SIZE = 256 * 1024 * 1024;

  /**
   * @brief Drop bytes that follow the PNG IEND chunk.
   * @details Clipboard memory blocks can be larger than the data an application wrote into them.
   *
   * @param png Clipboard bytes that start with a PNG signature.
   * @return The PNG up to and including its IEND chunk, or no value when the data is not a complete PNG.
   */
  std::optional<std::string_view> trim_png(std::string_view png);

  /**
   * @brief Validate a PNG and read its dimensions without decoding the pixels.
   *
   * @param png PNG bytes.
   * @return Width and height, or no value when the data is not a decodable PNG.
   */
  std::optional<std::pair<std::uint32_t, std::uint32_t>> png_size(std::string_view png);

  /**
   * @brief Convert a packed DIB, as stored in CF_DIB or CF_DIBV5, to PNG.
   *
   * @param dib Bitmap header, optional masks and color table, followed by the pixels.
   * @param max_size Largest PNG size to return.
   * @return PNG bytes, or no value when the DIB is malformed or the PNG exceeds `max_size`.
   */
  std::optional<std::string> dib_to_png(std::span<const std::uint8_t> dib, std::size_t max_size);

  /**
   * @brief Decode a PNG into a bottom-up 32 bpp CF_DIBV5 payload with straight alpha.
   *
   * @param png PNG bytes received from the client.
   * @param max_size Largest DIB payload to produce.
   * @return Packed DIBV5, or no value when the PNG is invalid or the DIB would exceed `max_size`.
   */
  std::optional<std::vector<std::uint8_t>> png_to_dibv5(std::string_view png, std::size_t max_size);
}  // namespace platf::clipboard
