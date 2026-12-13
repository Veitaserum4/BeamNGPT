#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// A small lenient JSON reader for BeamNG's level files: accepts // and /* */
// comments, trailing commas, and the newline-delimited object streams of
// items.level.json. Values are immutable after parsing.
namespace beampt::json {

struct Value {
  enum class Type : uint8_t { Null, Bool, Number, String, Array, Object };
  Type type = Type::Null;
  bool boolean = false;
  double number = 0;
  std::string string;
  std::vector<Value> array;
  // Insertion order is kept (BeamNG's Stages order matters, keys rarely).
  std::vector<std::pair<std::string, Value>> object;

  bool isNull() const { return type == Type::Null; }
  bool isObject() const { return type == Type::Object; }
  bool isArray() const { return type == Type::Array; }
  bool isString() const { return type == Type::String; }
  bool isNumber() const { return type == Type::Number; }

  // Object member, or a shared null value.
  const Value &operator[](std::string_view key) const;
  // Array element, or a shared null value.
  const Value &operator[](size_t index) const;
  size_t size() const { return type == Type::Array ? array.size() : object.size(); }

  // Lenient conversions: BeamNG stores many numbers and booleans as strings
  // ("1", "0.5", "true").
  double asNumber(double fallback = 0) const;
  bool asBool(bool fallback = false) const;
  std::string asString(std::string_view fallback = {}) const;
};

// Parses one document. False (and error set) on malformed input.
bool parse(std::string_view text, Value &out, std::string *error = nullptr);
// Parses a stream of whitespace-separated top-level values (items.level.json).
bool parseStream(std::string_view text, std::vector<Value> &out, std::string *error = nullptr);

} // namespace beampt::json
