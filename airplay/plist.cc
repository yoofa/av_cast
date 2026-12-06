/*
 * plist.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/plist.h"

#include <array>
#include <cstring>
#include <limits>
#include <utility>

namespace ave {
namespace cast {
namespace airplay {

namespace {

constexpr std::array<uint8_t, 8> kBplistHeader = {'b', 'p', 'l', 'i',
                                                  's', 't', '0', '0'};
constexpr size_t kTrailerSize = 32;
constexpr size_t kMaxNestingDepth = 64;
constexpr uint64_t kMaxObjectCount = 65536;

void AppendBe16(std::vector<uint8_t>* buf, uint16_t v) {
  buf->push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  buf->push_back(static_cast<uint8_t>(v & 0xFF));
}

void AppendBe32(std::vector<uint8_t>* buf, uint32_t v) {
  buf->push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
  buf->push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  buf->push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  buf->push_back(static_cast<uint8_t>(v & 0xFF));
}

void AppendBe64(std::vector<uint8_t>* buf, uint64_t v) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    buf->push_back(static_cast<uint8_t>((v >> shift) & 0xFF));
  }
}

void AppendSizedBe(std::vector<uint8_t>* buf, uint64_t v, uint8_t byte_width) {
  for (int i = static_cast<int>(byte_width) - 1; i >= 0; --i) {
    buf->push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
  }
}

uint64_t ReadSizedBe(const uint8_t* ptr, size_t width) {
  uint64_t out = 0;
  for (size_t i = 0; i < width; ++i) {
    out = (out << 8) | ptr[i];
  }
  return out;
}

uint8_t MinByteWidth(uint64_t max_value) {
  if (max_value <= 0xFFULL) {
    return 1;
  }
  if (max_value <= 0xFFFFULL) {
    return 2;
  }
  if (max_value <= 0xFFFFFFFFULL) {
    return 4;
  }
  return 8;
}

void AppendUnsignedIntObject(std::vector<uint8_t>* buf, uint64_t v) {
  if (v <= 0xFFULL) {
    buf->push_back(0x10);
    buf->push_back(static_cast<uint8_t>(v));
  } else if (v <= 0xFFFFULL) {
    buf->push_back(0x11);
    AppendBe16(buf, static_cast<uint16_t>(v));
  } else if (v <= 0xFFFFFFFFULL) {
    buf->push_back(0x12);
    AppendBe32(buf, static_cast<uint32_t>(v));
  } else if (v <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    buf->push_back(0x13);
    AppendBe64(buf, v);
  } else {
    // Apple bplist00 encodes unsigned 64-bit values > INT64_MAX as 16-byte
    // big-endian integers (0x14) with 8 leading zero bytes.
    buf->push_back(0x14);
    AppendBe64(buf, 0);
    AppendBe64(buf, v);
  }
}

void AppendSignedIntObject(std::vector<uint8_t>* buf, int64_t v) {
  if (v >= 0) {
    AppendUnsignedIntObject(buf, static_cast<uint64_t>(v));
    return;
  }
  // Negative integers in bplist00 are always encoded as 8-byte signed BE.
  buf->push_back(0x13);
  AppendBe64(buf, static_cast<uint64_t>(v));
}

void AppendMarkerAndLength(std::vector<uint8_t>* buf,
                           uint8_t high_nibble,
                           size_t length) {
  if (length < 15) {
    buf->push_back(static_cast<uint8_t>((high_nibble << 4) | length));
  } else {
    buf->push_back(static_cast<uint8_t>((high_nibble << 4) | 0x0F));
    AppendUnsignedIntObject(buf, static_cast<uint64_t>(length));
  }
}

bool IsPureAscii(const std::string& s) {
  for (unsigned char c : s) {
    if (c >= 0x80) {
      return false;
    }
  }
  return true;
}

std::vector<uint16_t> Utf8ToUtf16(const std::string& s) {
  std::vector<uint16_t> out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    uint32_t cp = 0;
    const auto b0 = static_cast<uint8_t>(s[i]);
    if (b0 < 0x80) {
      cp = b0;
      ++i;
    } else if ((b0 & 0xE0) == 0xC0 && i + 1 < s.size()) {
      cp = ((b0 & 0x1FU) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3FU);
      i += 2;
    } else if ((b0 & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = ((b0 & 0x0FU) << 12) |
           ((static_cast<uint8_t>(s[i + 1]) & 0x3FU) << 6) |
           (static_cast<uint8_t>(s[i + 2]) & 0x3FU);
      i += 3;
    } else if ((b0 & 0xF8) == 0xF0 && i + 3 < s.size()) {
      cp = ((b0 & 0x07U) << 18) |
           ((static_cast<uint8_t>(s[i + 1]) & 0x3FU) << 12) |
           ((static_cast<uint8_t>(s[i + 2]) & 0x3FU) << 6) |
           (static_cast<uint8_t>(s[i + 3]) & 0x3FU);
      i += 4;
    } else {
      cp = 0xFFFD;
      ++i;
    }
    if (cp <= 0xFFFF) {
      out.push_back(static_cast<uint16_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<uint16_t>(0xD800 + ((cp >> 10) & 0x3FF)));
      out.push_back(static_cast<uint16_t>(0xDC00 + (cp & 0x3FF)));
    }
  }
  return out;
}

std::string Utf16BeToUtf8(const uint8_t* ptr, size_t code_units) {
  std::string out;
  out.reserve(code_units * 2);
  size_t i = 0;
  while (i < code_units) {
    uint32_t cp = (static_cast<uint32_t>(ptr[i * 2]) << 8) | ptr[i * 2 + 1];
    ++i;
    if (cp >= 0xD800 && cp <= 0xDBFF && i < code_units) {
      const uint32_t low =
          (static_cast<uint32_t>(ptr[i * 2]) << 8) | ptr[i * 2 + 1];
      if (low >= 0xDC00 && low <= 0xDFFF) {
        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
        ++i;
      }
    }
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

// Flattened encoder representation referencing child object indices.
struct FlatNode {
  const PlistValue* value = nullptr;
  std::vector<uint64_t> child_refs;  // Array items, or dict keys then values.
  std::string key_string;            // Non-empty for synthetic dict key nodes.
  bool is_dict_key = false;
};

class BplistEncoder {
 public:
  status_t Encode(const PlistValue& root, std::vector<uint8_t>* out) {
    if (!out) {
      return BAD_VALUE;
    }
    nodes_.clear();
    const uint64_t root_ref = Flatten(root, 0);
    if (root_ref == UINT64_MAX) {
      return BAD_VALUE;
    }

    const uint64_t num_objects = nodes_.size();
    const uint8_t ref_size =
        MinByteWidth(num_objects > 0 ? num_objects - 1 : 0);

    out->clear();
    out->insert(out->end(), std::begin(kBplistHeader), std::end(kBplistHeader));

    std::vector<uint64_t> offsets(num_objects, 0);
    for (uint64_t i = 0; i < num_objects; ++i) {
      offsets[i] = out->size();
      const FlatNode& node = nodes_[i];
      if (node.is_dict_key) {
        WriteString(out, node.key_string);
        continue;
      }
      const PlistValue& v = *node.value;
      switch (v.type()) {
        case PlistValue::Type::kNull:
          out->push_back(0x00);
          break;
        case PlistValue::Type::kBool:
          out->push_back(v.AsBool() ? 0x09 : 0x08);
          break;
        case PlistValue::Type::kInt:
          AppendSignedIntObject(out, v.AsInt());
          break;
        case PlistValue::Type::kUint:
          AppendUnsignedIntObject(out, v.AsUint());
          break;
        case PlistValue::Type::kReal: {
          out->push_back(0x23);  // 8-byte IEEE 754 double.
          uint64_t bits = 0;
          const double d = v.AsReal();
          std::memcpy(&bits, &d, sizeof(bits));
          AppendBe64(out, bits);
          break;
        }
        case PlistValue::Type::kString:
          WriteString(out, v.AsString());
          break;
        case PlistValue::Type::kData: {
          const auto& bytes = v.AsData();
          AppendMarkerAndLength(out, 0x4, bytes.size());
          out->insert(out->end(), bytes.begin(), bytes.end());
          break;
        }
        case PlistValue::Type::kArray:
          AppendMarkerAndLength(out, 0xA, node.child_refs.size());
          for (uint64_t ref : node.child_refs) {
            AppendSizedBe(out, ref, ref_size);
          }
          break;
        case PlistValue::Type::kDict: {
          const size_t pair_count = node.child_refs.size() / 2;
          AppendMarkerAndLength(out, 0xD, pair_count);
          for (uint64_t ref : node.child_refs) {
            AppendSizedBe(out, ref, ref_size);
          }
          break;
        }
      }
    }

    const uint64_t offset_table_offset = out->size();
    const uint8_t offset_size = MinByteWidth(offset_table_offset);
    for (uint64_t off : offsets) {
      AppendSizedBe(out, off, offset_size);
    }

    // 32-byte trailer: 6 unused bytes + offset_size + ref_size + 3x uint64 BE.
    for (int i = 0; i < 6; ++i) {
      out->push_back(0);
    }
    out->push_back(offset_size);
    out->push_back(ref_size);
    AppendBe64(out, num_objects);
    AppendBe64(out, root_ref);
    AppendBe64(out, offset_table_offset);
    return OK;
  }

 private:
  static void WriteString(std::vector<uint8_t>* out, const std::string& s) {
    if (IsPureAscii(s)) {
      AppendMarkerAndLength(out, 0x5, s.size());
      out->insert(out->end(), s.begin(), s.end());
    } else {
      const auto utf16 = Utf8ToUtf16(s);
      AppendMarkerAndLength(out, 0x6, utf16.size());
      for (uint16_t u : utf16) {
        AppendBe16(out, u);
      }
    }
  }

  uint64_t Flatten(const PlistValue& value, size_t depth) {
    if (depth > kMaxNestingDepth || nodes_.size() >= kMaxObjectCount) {
      return UINT64_MAX;
    }
    const uint64_t my_idx = nodes_.size();
    nodes_.push_back(FlatNode{.value = &value});

    if (value.is_array()) {
      std::vector<uint64_t> refs;
      refs.reserve(value.AsArray().size());
      for (const auto& elem : value.AsArray()) {
        const uint64_t ref = Flatten(elem, depth + 1);
        if (ref == UINT64_MAX) {
          return UINT64_MAX;
        }
        refs.push_back(ref);
      }
      nodes_[my_idx].child_refs = std::move(refs);
    } else if (value.is_dict()) {
      const auto& dict = value.AsDict();
      std::vector<uint64_t> key_refs;
      std::vector<uint64_t> val_refs;
      key_refs.reserve(dict.size());
      val_refs.reserve(dict.size());
      for (const auto& [k, v] : dict) {
        if (nodes_.size() >= kMaxObjectCount) {
          return UINT64_MAX;
        }
        const uint64_t k_idx = nodes_.size();
        FlatNode key_node;
        key_node.key_string = k;
        key_node.is_dict_key = true;
        nodes_.push_back(std::move(key_node));
        key_refs.push_back(k_idx);
      }
      for (const auto& [k, v] : dict) {
        const uint64_t v_ref = Flatten(v, depth + 1);
        if (v_ref == UINT64_MAX) {
          return UINT64_MAX;
        }
        val_refs.push_back(v_ref);
      }
      std::vector<uint64_t> combined;
      combined.reserve(key_refs.size() + val_refs.size());
      combined.insert(combined.end(), key_refs.begin(), key_refs.end());
      combined.insert(combined.end(), val_refs.begin(), val_refs.end());
      nodes_[my_idx].child_refs = std::move(combined);
    }
    return my_idx;
  }

  std::vector<FlatNode> nodes_;
};

class BplistDecoder {
 public:
  status_t Decode(const uint8_t* data, size_t size, PlistValue* out) {
    if (!data || !out || size < sizeof(kBplistHeader) + kTrailerSize) {
      return BAD_VALUE;
    }
    if (std::memcmp(data, kBplistHeader.data(), kBplistHeader.size()) != 0) {
      return BAD_VALUE;
    }

    data_ = data;
    size_ = size;

    const uint8_t* trailer = data + size - kTrailerSize;
    offset_size_ = trailer[6];
    ref_size_ = trailer[7];
    num_objects_ = ReadSizedBe(trailer + 8, 8);
    const uint64_t top_object = ReadSizedBe(trailer + 16, 8);
    offset_table_offset_ = ReadSizedBe(trailer + 24, 8);

    if (offset_size_ == 0 || offset_size_ > 8 || ref_size_ == 0 ||
        ref_size_ > 8 || num_objects_ == 0 || num_objects_ > kMaxObjectCount ||
        top_object >= num_objects_) {
      return BAD_VALUE;
    }
    const uint64_t table_bytes = num_objects_ * offset_size_;
    if (offset_table_offset_ < sizeof(kBplistHeader) ||
        offset_table_offset_ > size - kTrailerSize ||
        table_bytes > (size - kTrailerSize) - offset_table_offset_) {
      return BAD_VALUE;
    }

    return ParseObject(top_object, 0, out);
  }

 private:
  bool ReadLength(size_t* pos, uint8_t low_nibble, uint64_t* length_out) const {
    if (low_nibble < 0x0F) {
      *length_out = low_nibble;
      return true;
    }
    if (*pos >= offset_table_offset_) {
      return false;
    }
    const uint8_t int_marker = data_[*pos];
    ++(*pos);
    if ((int_marker & 0xF0) != 0x10) {
      return false;
    }
    const uint8_t power = int_marker & 0x0F;
    if (power > 3) {
      return false;
    }
    const size_t byte_len = size_t{1} << power;
    if (*pos + byte_len > offset_table_offset_) {
      return false;
    }
    *length_out = ReadSizedBe(data_ + *pos, byte_len);
    *pos += byte_len;
    return true;
  }

  status_t ParseObject(uint64_t obj_ref, size_t depth, PlistValue* out) const {
    if (depth > kMaxNestingDepth || obj_ref >= num_objects_) {
      return BAD_VALUE;
    }
    const uint64_t off_pos = offset_table_offset_ + obj_ref * offset_size_;
    const uint64_t obj_offset = ReadSizedBe(data_ + off_pos, offset_size_);
    if (obj_offset < sizeof(kBplistHeader) ||
        obj_offset >= offset_table_offset_) {
      return BAD_VALUE;
    }

    auto pos = static_cast<size_t>(obj_offset);
    const uint8_t marker = data_[pos++];
    const uint8_t high = (marker >> 4) & 0x0F;
    const uint8_t low = marker & 0x0F;

    switch (high) {
      case 0x0:
        if (low == 0x00) {
          *out = PlistValue::MakeNull();
          return OK;
        }
        if (low == 0x08) {
          *out = PlistValue::MakeBool(false);
          return OK;
        }
        if (low == 0x09) {
          *out = PlistValue::MakeBool(true);
          return OK;
        }
        return BAD_VALUE;

      case 0x1: {
        if (low > 4) {
          return BAD_VALUE;
        }
        const size_t byte_len = size_t{1} << low;
        if (pos + byte_len > offset_table_offset_) {
          return BAD_VALUE;
        }
        if (byte_len == 16) {
          // 16-byte big-endian int (Apple uses this for uint64 > INT64_MAX).
          const uint64_t hi = ReadSizedBe(data_ + pos, 8);
          const uint64_t lo = ReadSizedBe(data_ + pos + 8, 8);
          if (hi != 0) {
            return BAD_VALUE;
          }
          *out = PlistValue::MakeUint(lo);
          return OK;
        }
        const uint64_t raw = ReadSizedBe(data_ + pos, byte_len);
        if (byte_len == 8 && (raw & (uint64_t{1} << 63)) != 0) {
          *out = PlistValue::MakeInt(static_cast<int64_t>(raw));
        } else {
          *out = PlistValue::MakeUint(raw);
        }
        return OK;
      }

      case 0x2: {
        if (low != 2 && low != 3) {
          return BAD_VALUE;
        }
        const size_t byte_len = size_t{1} << low;
        if (pos + byte_len > offset_table_offset_) {
          return BAD_VALUE;
        }
        if (byte_len == 4) {
          const auto bits = static_cast<uint32_t>(ReadSizedBe(data_ + pos, 4));
          float f = 0.0f;
          std::memcpy(&f, &bits, sizeof(f));
          *out = PlistValue::MakeReal(static_cast<double>(f));
        } else {
          const uint64_t bits = ReadSizedBe(data_ + pos, 8);
          double d = 0.0;
          std::memcpy(&d, &bits, sizeof(d));
          *out = PlistValue::MakeReal(d);
        }
        return OK;
      }

      case 0x3: {
        // Date: 8-byte IEEE 754 double (seconds since 2001-01-01).
        if (low != 3 || pos + 8 > offset_table_offset_) {
          return BAD_VALUE;
        }
        const uint64_t bits = ReadSizedBe(data_ + pos, 8);
        double d = 0.0;
        std::memcpy(&d, &bits, sizeof(d));
        *out = PlistValue::MakeReal(d);
        return OK;
      }

      case 0x4: {
        uint64_t len = 0;
        if (!ReadLength(&pos, low, &len) || len > offset_table_offset_ - pos) {
          return BAD_VALUE;
        }
        *out = PlistValue::MakeData(data_ + pos, static_cast<size_t>(len));
        return OK;
      }

      case 0x5: {
        uint64_t len = 0;
        if (!ReadLength(&pos, low, &len) || len > offset_table_offset_ - pos) {
          return BAD_VALUE;
        }
        *out = PlistValue::MakeString(
            std::string(reinterpret_cast<const char*>(data_ + pos),
                        static_cast<size_t>(len)));
        return OK;
      }

      case 0x6: {
        uint64_t count = 0;
        if (!ReadLength(&pos, low, &count) ||
            count > (offset_table_offset_ - pos) / 2) {
          return BAD_VALUE;
        }
        *out = PlistValue::MakeString(
            Utf16BeToUtf8(data_ + pos, static_cast<size_t>(count)));
        return OK;
      }

      case 0xA: {
        uint64_t count = 0;
        if (!ReadLength(&pos, low, &count) ||
            count > (offset_table_offset_ - pos) / ref_size_) {
          return BAD_VALUE;
        }
        PlistValue::Array arr;
        arr.reserve(static_cast<size_t>(count));
        for (uint64_t i = 0; i < count; ++i) {
          const uint64_t ref =
              ReadSizedBe(data_ + pos + i * ref_size_, ref_size_);
          PlistValue elem;
          status_t err = ParseObject(ref, depth + 1, &elem);
          if (err != OK) {
            return err;
          }
          arr.push_back(std::move(elem));
        }
        *out = PlistValue::MakeArray(std::move(arr));
        return OK;
      }

      case 0xD: {
        uint64_t count = 0;
        if (!ReadLength(&pos, low, &count) ||
            count > (offset_table_offset_ - pos) / (2ULL * ref_size_)) {
          return BAD_VALUE;
        }
        PlistValue::Dict dict;
        const size_t val_base = pos + static_cast<size_t>(count) * ref_size_;
        for (uint64_t i = 0; i < count; ++i) {
          const uint64_t key_ref =
              ReadSizedBe(data_ + pos + i * ref_size_, ref_size_);
          const uint64_t val_ref =
              ReadSizedBe(data_ + val_base + i * ref_size_, ref_size_);
          PlistValue key_val;
          status_t err = ParseObject(key_ref, depth + 1, &key_val);
          if (err != OK || !key_val.is_string()) {
            return BAD_VALUE;
          }
          PlistValue item_val;
          err = ParseObject(val_ref, depth + 1, &item_val);
          if (err != OK) {
            return err;
          }
          dict[key_val.AsString()] = std::move(item_val);
        }
        *out = PlistValue::MakeDict(std::move(dict));
        return OK;
      }

      default:
        return BAD_VALUE;
    }
  }

  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  uint8_t offset_size_ = 0;
  uint8_t ref_size_ = 0;
  uint64_t num_objects_ = 0;
  uint64_t offset_table_offset_ = 0;
};

}  // namespace

// static
PlistValue PlistValue::MakeNull() {
  return {};
}

// static
PlistValue PlistValue::MakeBool(bool value) {
  PlistValue v;
  v.type_ = Type::kBool;
  v.bool_val_ = value;
  return v;
}

// static
PlistValue PlistValue::MakeInt(int64_t value) {
  PlistValue v;
  v.type_ = Type::kInt;
  v.int_val_ = value;
  return v;
}

// static
PlistValue PlistValue::MakeUint(uint64_t value) {
  PlistValue v;
  v.type_ = Type::kUint;
  v.uint_val_ = value;
  return v;
}

// static
PlistValue PlistValue::MakeReal(double value) {
  PlistValue v;
  v.type_ = Type::kReal;
  v.real_val_ = value;
  return v;
}

// static
PlistValue PlistValue::MakeString(std::string value) {
  PlistValue v;
  v.type_ = Type::kString;
  v.string_val_ = std::move(value);
  return v;
}

// static
PlistValue PlistValue::MakeData(Data value) {
  PlistValue v;
  v.type_ = Type::kData;
  v.data_val_ = std::move(value);
  return v;
}

// static
PlistValue PlistValue::MakeData(const uint8_t* data, size_t size) {
  Data bytes;
  if (data && size > 0) {
    bytes.assign(data, data + size);
  }
  return MakeData(std::move(bytes));
}

// static
PlistValue PlistValue::MakeArray(Array value) {
  PlistValue v;
  v.type_ = Type::kArray;
  v.array_val_ = std::move(value);
  return v;
}

// static
PlistValue PlistValue::MakeDict(Dict value) {
  PlistValue v;
  v.type_ = Type::kDict;
  v.dict_val_ = std::move(value);
  return v;
}

bool PlistValue::AsBool(bool default_value) const {
  if (type_ == Type::kBool) {
    return bool_val_;
  }
  if (type_ == Type::kUint) {
    return uint_val_ != 0;
  }
  if (type_ == Type::kInt) {
    return int_val_ != 0;
  }
  return default_value;
}

int64_t PlistValue::AsInt(int64_t default_value) const {
  if (type_ == Type::kInt) {
    return int_val_;
  }
  if (type_ == Type::kUint) {
    return static_cast<int64_t>(uint_val_);
  }
  return default_value;
}

uint64_t PlistValue::AsUint(uint64_t default_value) const {
  if (type_ == Type::kUint) {
    return uint_val_;
  }
  if (type_ == Type::kInt) {
    // Apple bplist00 has no separate signed/unsigned marker for 8-byte ints
    // (0x13). Unsigned 64-bit identifiers such as AirPlay's streamConnectionID
    // with bit 63 set are decoded as kInt and must preserve their raw 64-bit
    // value when read as uint64_t (matching libplist's plist_get_uint_val).
    return static_cast<uint64_t>(int_val_);
  }
  return default_value;
}

double PlistValue::AsReal(double default_value) const {
  if (type_ == Type::kReal) {
    return real_val_;
  }
  if (type_ == Type::kInt) {
    return static_cast<double>(int_val_);
  }
  if (type_ == Type::kUint) {
    return static_cast<double>(uint_val_);
  }
  return default_value;
}

const std::string& PlistValue::AsString() const {
  static const std::string kEmpty;
  return type_ == Type::kString ? string_val_ : kEmpty;
}

const PlistValue::Data& PlistValue::AsData() const {
  static const Data kEmpty;
  return type_ == Type::kData ? data_val_ : kEmpty;
}

const PlistValue::Array& PlistValue::AsArray() const {
  static const Array kEmpty;
  return type_ == Type::kArray ? array_val_ : kEmpty;
}

PlistValue::Array& PlistValue::MutableArray() {
  if (type_ != Type::kArray) {
    type_ = Type::kArray;
    array_val_.clear();
  }
  return array_val_;
}

const PlistValue::Dict& PlistValue::AsDict() const {
  static const Dict kEmpty;
  return type_ == Type::kDict ? dict_val_ : kEmpty;
}

PlistValue::Dict& PlistValue::MutableDict() {
  if (type_ != Type::kDict) {
    type_ = Type::kDict;
    dict_val_.clear();
  }
  return dict_val_;
}

const PlistValue* PlistValue::Find(const std::string& key) const {
  if (type_ != Type::kDict) {
    return nullptr;
  }
  auto it = dict_val_.find(key);
  return it != dict_val_.end() ? &it->second : nullptr;
}

void PlistValue::Set(const std::string& key, PlistValue value) {
  MutableDict()[key] = std::move(value);
}

void PlistValue::Append(PlistValue value) {
  MutableArray().push_back(std::move(value));
}

status_t PlistValue::ToBinary(std::vector<uint8_t>* out) const {
  BplistEncoder encoder;
  return encoder.Encode(*this, out);
}

// static
status_t PlistValue::FromBinary(const uint8_t* data,
                                size_t size,
                                PlistValue* out) {
  BplistDecoder decoder;
  return decoder.Decode(data, size, out);
}

// static
status_t PlistValue::FromBinary(const std::vector<uint8_t>& data,
                                PlistValue* out) {
  return FromBinary(data.data(), data.size(), out);
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
