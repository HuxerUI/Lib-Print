#include "print_internal.h"

#include <cstdint>

namespace huxerui::print::detail {
namespace {

std::uint16_t Read16(std::string_view bytes, std::size_t offset, bool little_endian = false) {
  const auto first = static_cast<unsigned char>(bytes[offset]);
  const auto second = static_cast<unsigned char>(bytes[offset + 1]);
  return little_endian ? first | (second << 8) : (first << 8) | second;
}

std::uint32_t Read32(std::string_view bytes, std::size_t offset, bool little_endian = false) {
  const std::uint32_t first = Read16(bytes, offset, little_endian);
  const std::uint32_t second = Read16(bytes, offset + 2, little_endian);
  return little_endian ? first | (second << 16) : (first << 16) | second;
}

std::optional<Size> Dpi(double x, double y, double units_per_inch) {
  if (x > 0 && y > 0) {
    return Size{static_cast<float>(x * units_per_inch), static_cast<float>(y * units_per_inch)};
  }
  return {};
}

std::optional<Size> PngDpi(std::string_view bytes) {
  bytes.remove_prefix(8);
  while (bytes.size() >= 12) {
    const auto length = Read32(bytes, 0);
    const auto type = bytes.substr(4, 4);
    if (length > bytes.size() - 12 || type == "IDAT" || type == "IEND") {
      break;
    }
    if (type == "pHYs" && length == 9 && bytes[16] == 1) {
      return Dpi(Read32(bytes, 8), Read32(bytes, 12), .0254);
    }
    bytes.remove_prefix(12 + static_cast<std::size_t>(length));
  }
  return {};
}

std::optional<Size> ExifDpi(std::string_view tiff) {
  if (tiff.size() < 8 || (!tiff.starts_with("II") && !tiff.starts_with("MM"))) {
    return {};
  }
  const bool little_endian = tiff.starts_with("II");
  if (Read16(tiff, 2, little_endian) != 42) {
    return {};
  }
  const auto directory = Read32(tiff, 4, little_endian);
  if (directory < 8 || directory > tiff.size() - 2) {
    return {};
  }
  const auto count = Read16(tiff, directory, little_endian);
  auto entries = tiff.substr(static_cast<std::size_t>(directory) + 2);
  if (count > entries.size() / 12) {
    return {};
  }
  constexpr std::uint16_t x_resolution = 282, y_resolution = 283, resolution_unit = 296;
  double x = 0;
  double y = 0;
  std::uint16_t unit = 2;
  for (std::uint16_t index = 0; index < count; ++index, entries.remove_prefix(12)) {
    const auto tag = Read16(entries, 0, little_endian);
    const auto type = Read16(entries, 2, little_endian);
    if (Read32(entries, 4, little_endian) != 1) {
      continue;
    }
    if (tag == resolution_unit && type == 3) {
      unit = Read16(entries, 8, little_endian);
    } else if ((tag == x_resolution || tag == y_resolution) && type == 5) {
      const auto offset = Read32(entries, 8, little_endian);
      if (offset <= tiff.size() - 8) {
        const auto denominator = Read32(tiff, offset + 4, little_endian);
        if (denominator != 0) {
          const double value = static_cast<double>(Read32(tiff, offset, little_endian)) / denominator;
          (tag == x_resolution ? x : y) = value;
        }
      }
    }
  }
  return unit == 2 || unit == 3 ? Dpi(x, y, unit == 3 ? 2.54 : 1.0) : std::nullopt;
}

std::optional<Size> JpegDpi(std::string_view bytes) {
  bytes.remove_prefix(2);
  std::optional<Size> jfif;
  while (bytes.starts_with('\xff')) {
    bytes.remove_prefix(1);
    if (bytes.empty()) {
      break;
    }
    const auto marker = static_cast<unsigned char>(bytes.front());
    if (marker == 0xff) {
      continue;
    }
    bytes.remove_prefix(1);
    if (marker == 0xda || marker == 0xd9 || bytes.size() < 2) {
      break;
    }
    const auto length = Read16(bytes, 0);
    if (length < 2 || length > bytes.size()) {
      break;
    }
    const auto data = bytes.substr(2, length - 2);
    bytes.remove_prefix(length);
    if (marker == 0xe1 && data.starts_with(std::string_view("Exif\0\0", 6))) {
      if (auto exif = ExifDpi(data.substr(6))) {
        return exif;
      }
    } else if (marker == 0xe0 && data.size() >= 12 && data.starts_with(std::string_view("JFIF\0", 5))) {
      const auto unit = data[7];
      if (unit == 1 || unit == 2) {
        jfif = Dpi(Read16(data, 8), Read16(data, 10), unit == 2 ? 2.54 : 1.0);
      }
    }
  }
  return jfif;
}

} // namespace

Size ImageDpi(const Document& document) {
  const std::string_view bytes(reinterpret_cast<const char*>(document.bytes->data()), document.bytes->size());
  constexpr Size fallback{96.0F, 96.0F};
  if (document.format == FileFormat::Png && bytes.starts_with("\x89PNG\r\n\x1a\n")) {
    return PngDpi(bytes).value_or(fallback);
  }
  if (document.format == FileFormat::Jpeg && bytes.starts_with("\xff\xd8")) {
    return JpegDpi(bytes).value_or(fallback);
  }
  return fallback;
}

} // namespace huxerui::print::detail
