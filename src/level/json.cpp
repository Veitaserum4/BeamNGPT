#include "level/json.h"

#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace beampt::json {
namespace {

const Value kNull;

struct Parser {
  const char *p, *end;
  std::string error;

  void skip() {
    while (p < end) {
      if (std::isspace(static_cast<unsigned char>(*p))) {
        ++p;
      } else if (*p == '/' && p + 1 < end && p[1] == '/') {
        while (p < end && *p != '\n')
          ++p;
      } else if (*p == '/' && p + 1 < end && p[1] == '*') {
        p += 2;
        while (p + 1 < end && !(p[0] == '*' && p[1] == '/'))
          ++p;
        p = p + 1 < end ? p + 2 : end;
      } else {
        break;
      }
    }
  }

  bool fail(const char *what) {
    if (error.empty())
      error = what;
    return false;
  }

  static void appendUtf8(std::string &s, uint32_t c) {
    if (c < 0x80) {
      s += char(c);
    } else if (c < 0x800) {
      s += char(0xC0 | (c >> 6));
      s += char(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      s += char(0xE0 | (c >> 12));
      s += char(0x80 | ((c >> 6) & 0x3F));
      s += char(0x80 | (c & 0x3F));
    } else {
      s += char(0xF0 | (c >> 18));
      s += char(0x80 | ((c >> 12) & 0x3F));
      s += char(0x80 | ((c >> 6) & 0x3F));
      s += char(0x80 | (c & 0x3F));
    }
  }

  bool hex4(uint32_t &c) {
    if (end - p < 4)
      return false;
    c = 0;
    for (int i = 0; i < 4; ++i) {
      const char h = *p++;
      c <<= 4;
      if (h >= '0' && h <= '9')
        c |= h - '0';
      else if (h >= 'a' && h <= 'f')
        c |= h - 'a' + 10;
      else if (h >= 'A' && h <= 'F')
        c |= h - 'A' + 10;
      else
        return false;
    }
    return true;
  }

  bool string(std::string &out) {
    const char quote = *p++;
    out.clear();
    while (p < end && *p != quote) {
      if (*p == '\\' && p + 1 < end) {
        ++p;
        switch (*p++) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
          uint32_t c;
          if (!hex4(c))
            return fail("bad \\u escape");
          if (c >= 0xD800 && c < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
            p += 2;
            uint32_t lo;
            if (!hex4(lo))
              return fail("bad surrogate");
            c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
          }
          appendUtf8(out, c);
          break;
        }
        default: out += p[-1]; break;
        }
      } else {
        out += *p++;
      }
    }
    if (p >= end)
      return fail("unterminated string");
    ++p;
    return true;
  }

  bool value(Value &v, int depth) {
    if (depth > 256)
      return fail("nesting too deep");
    skip();
    if (p >= end)
      return fail("unexpected end");
    const char c = *p;
    if (c == '{') {
      ++p;
      v.type = Value::Type::Object;
      for (;;) {
        skip();
        if (p < end && *p == '}') {
          ++p;
          return true;
        }
        if (p >= end || (*p != '"' && *p != '\''))
          return fail("expected key");
        std::string key;
        if (!string(key))
          return false;
        skip();
        if (p >= end || *p != ':')
          return fail("expected ':'");
        ++p;
        v.object.emplace_back(std::move(key), Value{});
        if (!value(v.object.back().second, depth + 1))
          return false;
        skip();
        if (p < end && *p == ',') {
          ++p;
          continue;
        }
        if (p < end && *p == '}') {
          ++p;
          return true;
        }
        return fail("expected ',' or '}'");
      }
    }
    if (c == '[') {
      ++p;
      v.type = Value::Type::Array;
      for (;;) {
        skip();
        if (p < end && *p == ']') {
          ++p;
          return true;
        }
        v.array.emplace_back();
        if (!value(v.array.back(), depth + 1))
          return false;
        skip();
        if (p < end && *p == ',') {
          ++p;
          continue;
        }
        if (p < end && *p == ']') {
          ++p;
          return true;
        }
        return fail("expected ',' or ']'");
      }
    }
    if (c == '"' || c == '\'') {
      v.type = Value::Type::String;
      return string(v.string);
    }
    auto word = [&](const char *w) {
      const size_t n = std::strlen(w);
      if (size_t(end - p) >= n && std::memcmp(p, w, n) == 0) {
        p += n;
        return true;
      }
      return false;
    };
    if (word("true")) {
      v.type = Value::Type::Bool;
      v.boolean = true;
      return true;
    }
    if (word("false")) {
      v.type = Value::Type::Bool;
      return true;
    }
    if (word("null")) {
      return true;
    }
    if (word("NaN") || word("nan")) {
      v.type = Value::Type::Number;
      v.number = 0;
      return true;
    }
    if (c == '-' || c == '+' || c == '.' || std::isdigit(static_cast<unsigned char>(c))) {
      // strtod needs a terminated buffer: numbers are short.
      char buf[64];
      size_t n = 0;
      while (p + n < end && n < sizeof(buf) - 1 &&
             (std::isdigit(static_cast<unsigned char>(p[n])) || std::strchr("+-.eE", p[n])))
        ++n;
      std::memcpy(buf, p, n);
      buf[n] = 0;
      char *stop = nullptr;
      v.type = Value::Type::Number;
      v.number = std::strtod(buf, &stop);
      if (stop == buf)
        return fail("bad number");
      p += stop - buf;
      return true;
    }
    return fail("unexpected character");
  }
};

} // namespace

const Value &Value::operator[](std::string_view key) const {
  if (type != Type::Object)
    return kNull;
  for (const auto &kv : object)
    if (kv.first == key)
      return kv.second;
  return kNull;
}

const Value &Value::operator[](size_t index) const {
  if (type != Type::Array || index >= array.size())
    return kNull;
  return array[index];
}

double Value::asNumber(double fallback) const {
  switch (type) {
  case Type::Number: return number;
  case Type::Bool: return boolean ? 1 : 0;
  case Type::String: {
    char *stop = nullptr;
    const double d = std::strtod(string.c_str(), &stop);
    return stop == string.c_str() ? fallback : d;
  }
  default: return fallback;
  }
}

bool Value::asBool(bool fallback) const {
  switch (type) {
  case Type::Bool: return boolean;
  case Type::Number: return number != 0;
  case Type::String:
    if (string == "1" || string == "true" || string == "True")
      return true;
    if (string == "0" || string == "false" || string == "False" || string.empty())
      return false;
    return fallback;
  default: return fallback;
  }
}

std::string Value::asString(std::string_view fallback) const {
  if (type == Type::String)
    return string;
  if (type == Type::Number) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.9g", number);
    return buf;
  }
  if (type == Type::Bool)
    return boolean ? "1" : "0";
  return std::string(fallback);
}

bool parse(std::string_view text, Value &out, std::string *error) {
  Parser parser{text.data(), text.data() + text.size(), {}};
  // UTF-8 BOM.
  if (text.size() >= 3 && std::memcmp(text.data(), "\xEF\xBB\xBF", 3) == 0)
    parser.p += 3;
  out = Value{};
  bool ok = parser.value(out, 0);
  if (ok) {
    parser.skip();
    if (parser.p != parser.end)
      ok = parser.fail("trailing data");
  }
  if (!ok && error)
    *error = parser.error + " at offset " + std::to_string(parser.p - text.data());
  return ok;
}

bool parseStream(std::string_view text, std::vector<Value> &out, std::string *error) {
  Parser parser{text.data(), text.data() + text.size(), {}};
  if (text.size() >= 3 && std::memcmp(text.data(), "\xEF\xBB\xBF", 3) == 0)
    parser.p += 3;
  for (;;) {
    parser.skip();
    if (parser.p >= parser.end)
      return true;
    out.emplace_back();
    if (!parser.value(out.back(), 0)) {
      out.pop_back();
      if (error)
        *error = parser.error + " at offset " + std::to_string(parser.p - text.data());
      return false;
    }
  }
}

} // namespace beampt::json
