/**
 * @file src/platform/windows/clipboard.cpp
 * @brief Definitions for Windows clipboard text and image synchronization.
 */
// platform includes
#include <objidl.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <Windows.h>

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

// local includes
#include "clipboard.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"
#include "utf_utils.h"

using namespace std::literals;

namespace platf::clipboard {
  namespace {
    constexpr int OPEN_ATTEMPTS = 10;  ///< Attempts to open a clipboard that another application holds.
    constexpr auto OPEN_RETRY_DELAY = 10ms;  ///< Delay between clipboard open attempts.
    constexpr std::array<std::uint8_t, 8> PNG_SIGNATURE {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};  ///< PNG file signature.
    constexpr std::size_t PNG_CHUNK_OVERHEAD = 12;  ///< Length, type and CRC bytes around each PNG chunk's data.
    constexpr DWORD ALPHA_BITFIELDS = 6;  ///< BI_ALPHABITFIELDS, which older SDK headers lack.
    constexpr DWORD COLOR_SPACE_SRGB = 0x73524742;  ///< LCS_sRGB; the SDK macro is a multi-character literal that -Werror rejects.

    /**
     * @brief Release a COM interface owned by com_ptr_t.
     */
    struct com_release_t {
      /**
       * @brief Release the interface reference.
       * @param unknown Interface to release.
       */
      void operator()(IUnknown *unknown) const {
        unknown->Release();
      }
    };

    /**
     * @brief Owning pointer for a COM interface.
     */
    template<class T>
    using com_ptr_t = std::unique_ptr<T, com_release_t>;

    /**
     * @brief Initialize COM for the calling thread for the lifetime of the scope.
     */
    class com_scope_t {
    public:
      com_scope_t():
          status_ {CoInitializeEx(nullptr, COINIT_MULTITHREADED)} {
      }

      ~com_scope_t() {
        if (SUCCEEDED(status_)) {
          CoUninitialize();
        }
      }

      com_scope_t(const com_scope_t &) = delete;
      com_scope_t &operator=(const com_scope_t &) = delete;

      /**
       * @brief Whether COM calls can be made on this thread.
       * @return True when COM is initialized, including in another apartment mode.
       */
      [[nodiscard]] bool usable() const {
        return SUCCEEDED(status_) || status_ == RPC_E_CHANGED_MODE;
      }

    private:
      HRESULT status_;  ///< Result of CoInitializeEx.
    };

    /**
     * @brief Create the WIC imaging factory.
     * @return Factory, or null when WIC is unavailable.
     */
    com_ptr_t<IWICImagingFactory> make_wic_factory() {
      IWICImagingFactory *factory = nullptr;
      if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, reinterpret_cast<void **>(&factory)))) {
        return nullptr;
      }
      return com_ptr_t<IWICImagingFactory> {factory};
    }

    /**
     * @brief Decode the first frame of an encoded image held in memory.
     *
     * @param factory WIC factory.
     * @param bytes Encoded image.
     * @return Frame in its native pixel format, or null when decoding fails.
     */
    com_ptr_t<IWICBitmapFrameDecode> decode_frame(IWICImagingFactory *factory, std::span<const std::uint8_t> bytes) {
      // SHCreateMemStream copies the bytes, so the frame does not depend on the caller's buffer.
      com_ptr_t<IStream> stream {SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size()))};
      if (!stream) {
        return nullptr;
      }

      IWICBitmapDecoder *raw_decoder = nullptr;
      if (FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, &raw_decoder))) {
        return nullptr;
      }
      com_ptr_t<IWICBitmapDecoder> decoder {raw_decoder};

      IWICBitmapFrameDecode *frame = nullptr;
      if (FAILED(decoder->GetFrame(0, &frame))) {
        return nullptr;
      }
      return com_ptr_t<IWICBitmapFrameDecode> {frame};
    }

    /**
     * @brief Decode the first frame of an encoded image held in memory as 32 bpp BGRA.
     *
     * @param factory WIC factory.
     * @param bytes Encoded image.
     * @return Converted frame, or null when decoding fails.
     */
    com_ptr_t<IWICBitmapSource> decode_bgra(IWICImagingFactory *factory, std::span<const std::uint8_t> bytes) {
      const auto frame = decode_frame(factory, bytes);
      if (!frame) {
        return nullptr;
      }

      IWICBitmapSource *converted = nullptr;
      if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.get(), &converted))) {
        return nullptr;
      }
      return com_ptr_t<IWICBitmapSource> {converted};
    }

    /**
     * @brief View PNG text as bytes for WIC.
     * @param png PNG data.
     * @return Byte view of the same memory.
     */
    std::span<const std::uint8_t> as_bytes(std::string_view png) {
      return {reinterpret_cast<const std::uint8_t *>(png.data()), png.size()};
    }

    /**
     * @brief Encode a bitmap source as PNG.
     *
     * @param factory WIC factory.
     * @param source 32 bpp BGRA bitmap.
     * @param max_size Largest PNG size to return.
     * @return PNG bytes, or no value when encoding fails or exceeds `max_size`.
     */
    std::optional<std::string> encode_png(IWICImagingFactory *factory, IWICBitmapSource *source, std::size_t max_size) {
      IStream *raw_stream = nullptr;
      if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &raw_stream))) {
        return std::nullopt;
      }
      com_ptr_t<IStream> stream {raw_stream};

      IWICBitmapEncoder *raw_encoder = nullptr;
      if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &raw_encoder))) {
        return std::nullopt;
      }
      com_ptr_t<IWICBitmapEncoder> encoder {raw_encoder};
      if (FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache))) {
        return std::nullopt;
      }

      IWICBitmapFrameEncode *raw_frame = nullptr;
      if (FAILED(encoder->CreateNewFrame(&raw_frame, nullptr))) {
        return std::nullopt;
      }
      com_ptr_t<IWICBitmapFrameEncode> frame {raw_frame};

      UINT width = 0;
      UINT height = 0;
      WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
      if (FAILED(source->GetSize(&width, &height)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(width, height)) || FAILED(frame->SetPixelFormat(&format)) || FAILED(frame->WriteSource(source, nullptr)) || FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
        return std::nullopt;
      }

      STATSTG stat {};
      if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart > max_size) {
        return std::nullopt;
      }

      HGLOBAL memory = nullptr;
      if (FAILED(GetHGlobalFromStream(stream.get(), &memory))) {
        return std::nullopt;
      }
      const auto *bytes = static_cast<const char *>(GlobalLock(memory));
      if (!bytes) {
        return std::nullopt;
      }
      std::string png {bytes, static_cast<std::size_t>(stat.cbSize.QuadPart)};
      GlobalUnlock(memory);
      return png;
    }

    /**
     * @brief Read a big-endian 32-bit value.
     * @param bytes At least four bytes.
     * @return Decoded value.
     */
    std::uint32_t read_be32(const char *bytes) {
      const auto *data = reinterpret_cast<const unsigned char *>(bytes);
      return (std::uint32_t {data[0]} << 24) | (std::uint32_t {data[1]} << 16) | (std::uint32_t {data[2]} << 8) | std::uint32_t {data[3]};
    }

    /**
     * @brief Whether a copy of the color masks sits between a BITMAPV4HEADER or BITMAPV5HEADER and the pixels.
     * @details Those headers already hold the masks, yet Windows also writes them after the header when it
     * synthesizes CF_DIBV5 from CF_BITMAP. Applications that write CF_DIBV5 themselves omit the copy, so it is
     * recognized only when the bytes after the header equal the masks and still leave room for every pixel row.
     *
     * @param dib Packed DIB.
     * @param header Bitmap header at the start of the DIB.
     * @return True when the pixels follow a copy of the red, green and blue masks.
     */
    bool has_repeated_masks(std::span<const std::uint8_t> dib, const BITMAPINFOHEADER &header) {
      constexpr std::size_t masks_size = 3 * sizeof(DWORD);
      if (header.biCompression != BI_BITFIELDS || header.biSize < sizeof(BITMAPINFOHEADER) + masks_size || dib.size() < header.biSize + masks_size) {
        return false;
      }

      // Divide instead of multiplying stride by rows, which can overflow for forged dimensions.
      const std::uint64_t stride = (std::uint64_t {static_cast<std::uint32_t>(header.biWidth)} * header.biBitCount + 31) / 32 * 4;
      const std::uint64_t rows = header.biHeight < 0 ? -std::int64_t {header.biHeight} : header.biHeight;
      const std::uint64_t available = dib.size() - header.biSize - masks_size;
      if (rows != 0 && stride > available / rows) {
        return false;
      }
      return std::memcmp(dib.data() + header.biSize, dib.data() + sizeof(BITMAPINFOHEADER), masks_size) == 0;
    }

    /**
     * @brief Offset of the pixel array inside a packed DIB.
     *
     * @param dib Packed DIB.
     * @param header Bitmap header at the start of the DIB.
     * @return Bytes before the pixels.
     */
    std::size_t dib_pixel_offset(std::span<const std::uint8_t> dib, const BITMAPINFOHEADER &header) {
      std::size_t offset = header.biSize;
      if (header.biSize == sizeof(BITMAPINFOHEADER)) {
        if (header.biCompression == BI_BITFIELDS) {
          offset += 3 * sizeof(DWORD);
        } else if (header.biCompression == ALPHA_BITFIELDS) {
          offset += 4 * sizeof(DWORD);
        }
      } else if (has_repeated_masks(dib, header)) {
        offset += 3 * sizeof(DWORD);
      }

      std::size_t colors = header.biClrUsed;
      if (colors == 0 && header.biBitCount <= 8) {
        colors = std::size_t {1} << header.biBitCount;
      }
      return offset + colors * sizeof(RGBQUAD);
    }

    /**
     * @brief Open the clipboard with a short-lived owner window.
     * @details EmptyClipboard() assigns ownership to the window that opened the clipboard. Opening it
     * without a window leaves the clipboard ownerless, which makes SetClipboardData() unreliable. The
     * window is destroyed with the session, so no message loop is needed to answer WM_DESTROYCLIPBOARD.
     */
    class session_t {
    public:
      session_t() {
        static std::once_flag registered;
        std::call_once(registered, [] {
          WNDCLASSEXW window_class {};
          window_class.cbSize = sizeof(window_class);
          window_class.lpfnWndProc = DefWindowProcW;
          window_class.hInstance = GetModuleHandleW(nullptr);
          window_class.lpszClassName = WINDOW_CLASS;
          RegisterClassExW(&window_class);
        });

        window_ = CreateWindowExW(0, WINDOW_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!window_) {
          BOOST_LOG(debug) << "Unable to create clipboard owner window [0x"sv << util::hex(GetLastError()).to_string_view() << ']';
          return;
        }

        for (int attempt = 0; attempt < OPEN_ATTEMPTS; ++attempt) {
          if (OpenClipboard(window_)) {
            open_ = true;
            return;
          }
          std::this_thread::sleep_for(OPEN_RETRY_DELAY);
        }
        BOOST_LOG(debug) << "Clipboard is held by another application [0x"sv << util::hex(GetLastError()).to_string_view() << ']';
      }

      ~session_t() {
        if (open_) {
          CloseClipboard();
        }
        if (window_) {
          DestroyWindow(window_);
        }
      }

      session_t(const session_t &) = delete;
      session_t &operator=(const session_t &) = delete;

      /**
       * @brief Whether the clipboard is open.
       * @return True when clipboard calls can be made.
       */
      explicit operator bool() const {
        return open_;
      }

    private:
      static constexpr auto WINDOW_CLASS = L"SunshineClipboardOwner";  ///< Window class of the owner window.

      HWND window_ {};  ///< Message-only owner window.
      bool open_ {};  ///< Whether OpenClipboard() succeeded.
    };

    /**
     * @brief Clipboard format that browsers, Office and the Snipping Tool use for PNG data.
     * @return Registered format identifier.
     */
    UINT png_format() {
      static const UINT format = RegisterClipboardFormatW(L"PNG");
      return format;
    }

    /**
     * @brief Copy a clipboard format's memory block.
     * @details Must be called while the clipboard is open.
     *
     * @param format Clipboard format to read.
     * @return Bytes of the memory block, or no value when the format is absent.
     */
    std::optional<std::vector<std::uint8_t>> copy_format(UINT format) {
      const HANDLE handle = GetClipboardData(format);
      if (!handle) {
        return std::nullopt;
      }

      const auto *data = static_cast<const std::uint8_t *>(GlobalLock(handle));
      if (!data) {
        return std::nullopt;
      }
      std::vector<std::uint8_t> bytes {data, data + GlobalSize(handle)};
      GlobalUnlock(handle);
      return bytes;
    }

    /**
     * @brief Copy bytes into a movable global memory block for SetClipboardData().
     *
     * @param data Bytes to copy.
     * @param size Number of bytes.
     * @return Memory block, or null when allocation fails.
     */
    HGLOBAL make_global(const void *data, std::size_t size) {
      HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
      if (!memory) {
        return nullptr;
      }
      void *buffer = GlobalLock(memory);
      if (!buffer) {
        GlobalFree(memory);
        return nullptr;
      }
      std::memcpy(buffer, data, size);
      GlobalUnlock(memory);
      return memory;
    }

    /**
     * @brief Hand a memory block to the open clipboard, freeing it if the clipboard rejects it.
     *
     * @param format Clipboard format.
     * @param memory Memory block allocated with make_global().
     * @return True when the clipboard took ownership.
     */
    bool put_format(UINT format, HGLOBAL memory) {
      if (memory && SetClipboardData(format, memory)) {
        return true;
      }
      if (memory) {
        GlobalFree(memory);
      }
      return false;
    }
  }  // namespace

  std::optional<std::string_view> trim_png(std::string_view png) {
    if (png.size() < PNG_SIGNATURE.size() || std::memcmp(png.data(), PNG_SIGNATURE.data(), PNG_SIGNATURE.size()) != 0) {
      return std::nullopt;
    }

    std::size_t offset = PNG_SIGNATURE.size();
    while (png.size() - offset >= PNG_CHUNK_OVERHEAD) {
      const std::size_t data_length = read_be32(png.data() + offset);
      if (data_length > png.size() - offset - PNG_CHUNK_OVERHEAD) {
        return std::nullopt;
      }

      const auto type = png.substr(offset + 4, 4);
      offset += PNG_CHUNK_OVERHEAD + data_length;
      if (type == "IEND"sv) {
        return png.substr(0, offset);
      }
    }
    return std::nullopt;
  }

  std::optional<std::pair<std::uint32_t, std::uint32_t>> png_size(std::string_view png) {
    if (!trim_png(png)) {
      return std::nullopt;
    }

    const com_scope_t com;
    if (!com.usable()) {
      return std::nullopt;
    }
    const auto factory = make_wic_factory();
    if (!factory) {
      return std::nullopt;
    }
    const auto frame = decode_frame(factory.get(), as_bytes(png));
    UINT width = 0;
    UINT height = 0;
    if (!frame || FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0) {
      return std::nullopt;
    }
    return std::pair {std::uint32_t {width}, std::uint32_t {height}};
  }

  std::optional<std::string> dib_to_png(std::span<const std::uint8_t> dib, std::size_t max_size) {
    if (dib.size() < sizeof(BITMAPINFOHEADER)) {
      return std::nullopt;
    }

    BITMAPINFOHEADER header {};
    std::memcpy(&header, dib.data(), sizeof(header));
    const auto pixel_offset = dib_pixel_offset(dib, header);
    if (header.biSize < sizeof(BITMAPINFOHEADER) || pixel_offset >= dib.size()) {
      return std::nullopt;
    }

    // WIC decodes complete .bmp files, so prepend the file header that clipboard DIBs omit.
    BITMAPFILEHEADER file_header {};
    file_header.bfType = 0x4D42;  // "BM"
    file_header.bfSize = static_cast<DWORD>(sizeof(file_header) + dib.size());
    file_header.bfOffBits = static_cast<DWORD>(sizeof(file_header) + pixel_offset);

    std::vector<std::uint8_t> bmp(sizeof(file_header) + dib.size());
    std::memcpy(bmp.data(), &file_header, sizeof(file_header));
    std::memcpy(bmp.data() + sizeof(file_header), dib.data(), dib.size());

    const com_scope_t com;
    if (!com.usable()) {
      return std::nullopt;
    }
    const auto factory = make_wic_factory();
    if (!factory) {
      return std::nullopt;
    }
    const auto source = decode_bgra(factory.get(), bmp);
    if (!source) {
      return std::nullopt;
    }
    return encode_png(factory.get(), source.get(), max_size);
  }

  std::optional<std::vector<std::uint8_t>> png_to_dibv5(std::string_view png, std::size_t max_size) {
    const com_scope_t com;
    if (!com.usable()) {
      return std::nullopt;
    }
    const auto factory = make_wic_factory();
    if (!factory) {
      return std::nullopt;
    }
    const auto source = decode_bgra(factory.get(), as_bytes(png));
    if (!source) {
      return std::nullopt;
    }

    UINT width = 0;
    UINT height = 0;
    if (FAILED(source->GetSize(&width, &height)) || width == 0 || height == 0) {
      return std::nullopt;
    }

    const std::uint64_t stride = std::uint64_t {width} * 4;
    const std::uint64_t pixel_bytes = stride * height;
    if (pixel_bytes > max_size - std::min(max_size, sizeof(BITMAPV5HEADER)) || pixel_bytes > std::numeric_limits<UINT>::max()) {
      return std::nullopt;
    }

    BITMAPV5HEADER header {};
    header.bV5Size = sizeof(header);
    header.bV5Width = static_cast<LONG>(width);
    header.bV5Height = static_cast<LONG>(height);  // positive: bottom-up rows, which every consumer accepts
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5SizeImage = static_cast<DWORD>(pixel_bytes);
    header.bV5RedMask = 0x00FF0000;
    header.bV5GreenMask = 0x0000FF00;
    header.bV5BlueMask = 0x000000FF;
    header.bV5AlphaMask = 0xFF000000;
    header.bV5CSType = COLOR_SPACE_SRGB;
    header.bV5Intent = LCS_GM_IMAGES;

    std::vector<std::uint8_t> top_down(static_cast<std::size_t>(pixel_bytes));
    if (FAILED(source->CopyPixels(nullptr, static_cast<UINT>(stride), static_cast<UINT>(pixel_bytes), top_down.data()))) {
      return std::nullopt;
    }

    std::vector<std::uint8_t> dib(sizeof(header) + top_down.size());
    std::memcpy(dib.data(), &header, sizeof(header));
    for (UINT row = 0; row < height; ++row) {
      std::memcpy(dib.data() + sizeof(header) + (height - 1 - row) * stride, top_down.data() + row * stride, static_cast<std::size_t>(stride));
    }
    return dib;
  }
}  // namespace platf::clipboard

namespace platf {
  std::optional<std::string> get_clipboard_text() {
    const clipboard::session_t session;
    if (!session) {
      return std::nullopt;
    }

    const HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (!handle) {
      return std::nullopt;
    }

    const auto *wide_text = static_cast<const wchar_t *>(GlobalLock(handle));
    if (!wide_text) {
      return std::nullopt;
    }
    // The block may lack a terminator, so never read past its allocation.
    const std::size_t length = wcsnlen(wide_text, GlobalSize(handle) / sizeof(wchar_t));
    std::string text = utf_utils::to_utf8(std::wstring {wide_text, length});
    GlobalUnlock(handle);
    return text;
  }

  bool set_clipboard_text(const std::string &text) {
    const std::wstring wide_text = utf_utils::from_utf8(text);
    if (!text.empty() && wide_text.empty()) {
      return false;
    }

    HGLOBAL memory = clipboard::make_global(wide_text.c_str(), (wide_text.size() + 1) * sizeof(wchar_t));
    if (!memory) {
      return false;
    }

    const clipboard::session_t session;
    if (!session || !EmptyClipboard()) {
      GlobalFree(memory);
      return false;
    }
    return clipboard::put_format(CF_UNICODETEXT, memory);
  }

  std::optional<std::uint64_t> clipboard_change_count() {
    const DWORD sequence = GetClipboardSequenceNumber();
    if (sequence == 0) {
      return std::nullopt;
    }
    return sequence;
  }

  std::optional<std::string> get_clipboard_image_png(std::size_t max_size) {
    std::optional<std::vector<std::uint8_t>> png;
    std::optional<std::vector<std::uint8_t>> dib;
    {
      // Copy the data out and convert it after closing the clipboard, so other applications are not blocked.
      const clipboard::session_t session;
      if (!session) {
        return std::nullopt;
      }
      if (IsClipboardFormatAvailable(clipboard::png_format())) {
        png = clipboard::copy_format(clipboard::png_format());
      }
      if (!png) {
        dib = IsClipboardFormatAvailable(CF_DIBV5) ? clipboard::copy_format(CF_DIBV5) : clipboard::copy_format(CF_DIB);
      }
    }

    if (png) {
      const auto trimmed = clipboard::trim_png({reinterpret_cast<const char *>(png->data()), png->size()});
      if (trimmed && trimmed->size() <= max_size) {
        return std::string {*trimmed};
      }
      return std::nullopt;
    }
    if (dib) {
      return clipboard::dib_to_png(*dib, max_size);
    }
    return std::nullopt;
  }

  bool set_clipboard_image_png(const std::string &png) {
    // Reject data that is not a PNG before the user's clipboard is replaced.
    const auto size = clipboard::png_size(png);
    if (!size) {
      BOOST_LOG(warning) << "Ignoring clipboard image that is not a valid PNG"sv;
      return false;
    }

    auto dib = clipboard::png_to_dibv5(png, clipboard::MAX_DIB_SIZE);
    if (!dib) {
      BOOST_LOG(info) << "Publishing "sv << size->first << 'x' << size->second << " clipboard image as PNG only"sv;
    }

    HGLOBAL png_memory = clipboard::make_global(png.data(), png.size());
    HGLOBAL dib_memory = dib ? clipboard::make_global(dib->data(), dib->size()) : nullptr;
    if (!png_memory) {
      if (dib_memory) {
        GlobalFree(dib_memory);
      }
      return false;
    }

    const clipboard::session_t session;
    if (!session || !EmptyClipboard()) {
      GlobalFree(png_memory);
      if (dib_memory) {
        GlobalFree(dib_memory);
      }
      return false;
    }

    const bool published = clipboard::put_format(clipboard::png_format(), png_memory);
    if (dib_memory) {
      clipboard::put_format(CF_DIBV5, dib_memory);
    }
    return published;
  }
}  // namespace platf
