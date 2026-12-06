/*
 * plist.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_PLIST_H_
#define AV_CAST_AIRPLAY_PLIST_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "base/errors.h"

namespace ave {
namespace cast {
namespace airplay {

// Self-contained Apple Binary Property List (bplist00) value tree used by
// AirPlay RTSP/HTTP control endpoints (/info, SETUP, TEARDOWN, /audioMode,
// /feedback). Avoids external libplist build/cross-compilation dependencies.
class PlistValue {
 public:
  enum class Type {
    kNull = 0,
    kBool,
    kInt,
    kUint,
    kReal,
    kString,
    kData,
    kArray,
    kDict,
  };

  using Array = std::vector<PlistValue>;
  using Dict = std::map<std::string, PlistValue>;
  using Data = std::vector<uint8_t>;

  PlistValue() = default;

  static PlistValue MakeNull();
  static PlistValue MakeBool(bool value);
  static PlistValue MakeInt(int64_t value);
  static PlistValue MakeUint(uint64_t value);
  static PlistValue MakeReal(double value);
  static PlistValue MakeString(std::string value);
  static PlistValue MakeData(Data value);
  static PlistValue MakeData(const uint8_t* data, size_t size);
  static PlistValue MakeArray(Array value = {});
  static PlistValue MakeDict(Dict value = {});

  Type type() const { return type_; }
  bool is_null() const { return type_ == Type::kNull; }
  bool is_bool() const { return type_ == Type::kBool; }
  bool is_int() const { return type_ == Type::kInt; }
  bool is_uint() const { return type_ == Type::kUint; }
  bool is_integer() const {
    return type_ == Type::kInt || type_ == Type::kUint;
  }
  bool is_real() const { return type_ == Type::kReal; }
  bool is_string() const { return type_ == Type::kString; }
  bool is_data() const { return type_ == Type::kData; }
  bool is_array() const { return type_ == Type::kArray; }
  bool is_dict() const { return type_ == Type::kDict; }

  bool AsBool(bool default_value = false) const;
  int64_t AsInt(int64_t default_value = 0) const;
  uint64_t AsUint(uint64_t default_value = 0) const;
  double AsReal(double default_value = 0.0) const;
  const std::string& AsString() const;
  const Data& AsData() const;
  const Array& AsArray() const;
  Array& MutableArray();
  const Dict& AsDict() const;
  Dict& MutableDict();

  // Convenience dictionary lookup (returns nullptr if not a dict or key
  // absent).
  const PlistValue* Find(const std::string& key) const;
  void Set(const std::string& key, PlistValue value);
  void Append(PlistValue value);

  // Serializes this value tree into Apple binary plist (bplist00) format.
  status_t ToBinary(std::vector<uint8_t>* out) const;

  // Parses an Apple binary plist (bplist00) buffer into `out`.
  static status_t FromBinary(const uint8_t* data, size_t size, PlistValue* out);
  static status_t FromBinary(const std::vector<uint8_t>& data, PlistValue* out);

 private:
  Type type_ = Type::kNull;
  bool bool_val_ = false;
  int64_t int_val_ = 0;
  uint64_t uint_val_ = 0;
  double real_val_ = 0.0;
  std::string string_val_;
  Data data_val_;
  Array array_val_;
  Dict dict_val_;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_PLIST_H_
