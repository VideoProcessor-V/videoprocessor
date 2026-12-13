// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cctype>
#include <cstdlib>
#include <limits>
#include <locale>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

// A minimal JSON reader for the TrainKit's export_<net>.json files and the test reference cases.
//
// Why its own: VP has no JSON library, and the export files are small, machine-written and
// trusted only as data (strings, numbers, objects, arrays, true/false/null). Nothing here is
// used for writing. Header-only, C++14, no Windows.
namespace VpNets
{
	struct Json
	{
		enum class Kind { Null, Bool, Number, String, Array, Object };
		Kind kind = Kind::Null;
		bool boolean = false;
		double number = 0.0;
		std::string text;                     // String; for Number, the literal as written
		std::vector<Json> items;              // Array
		std::map<std::string, Json> fields;   // Object

		bool IsObject() const { return kind == Kind::Object; }
		bool Has(const std::string& key) const { return kind == Kind::Object && fields.count(key) != 0; }
		const Json& operator[](const std::string& key) const
		{
			static const Json kNull;
			if (kind != Kind::Object) return kNull;
			const auto it = fields.find(key);
			return it == fields.end() ? kNull : it->second;
		}
		// A scalar as text: strings as is, numbers as written, bools "true"/"false".
		std::string AsText() const
		{
			switch (kind)
			{
			case Kind::String: case Kind::Number: return text;
			case Kind::Bool: return boolean ? "true" : "false";
			default: return std::string();
			}
		}
	};

	namespace JsonDetail
	{
		struct Reader
		{
			const std::string& s;
			size_t i = 0;
			std::string error;
			explicit Reader(const std::string& src) : s(src) {}

			void Ws() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i; }
			bool Fail(const char* what) { if (error.empty()) error = std::string(what) + " at offset " + std::to_string(i); return false; }

			static void PutUtf8(std::string& out, unsigned cp)
			{
				if (cp < 0x80u) out += static_cast<char>(cp);
				else if (cp < 0x800u)
				{
					out += static_cast<char>(0xC0u | (cp >> 6));
					out += static_cast<char>(0x80u | (cp & 0x3Fu));
				}
				else if (cp < 0x10000u)
				{
					out += static_cast<char>(0xE0u | (cp >> 12));
					out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
					out += static_cast<char>(0x80u | (cp & 0x3Fu));
				}
				else if (cp <= 0x10FFFFu)
				{
					out += static_cast<char>(0xF0u | (cp >> 18));
					out += static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
					out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
					out += static_cast<char>(0x80u | (cp & 0x3Fu));
				}
			}

			bool ParseHex4(unsigned& outCp)
			{
				if (i + 4 > s.size()) return Fail("bad \\u escape");
				unsigned cp = 0;
				for (size_t k = 0; k < 4; ++k)
				{
					const unsigned char ch = static_cast<unsigned char>(s[i + k]);
					if (!std::isxdigit(ch)) return Fail("bad \\u escape");
					unsigned d = 0;
					if (ch >= '0' && ch <= '9') d = static_cast<unsigned>(ch - '0');
					else if (ch >= 'a' && ch <= 'f') d = static_cast<unsigned>(10 + (ch - 'a'));
					else d = static_cast<unsigned>(10 + (ch - 'A'));
					cp = (cp << 4) | d;
				}
				i += 4;
				outCp = cp;
				return true;
			}

			bool String(std::string& out)
			{
				if (i >= s.size() || s[i] != '"') return Fail("expected a string");
				++i;
				while (i < s.size() && s[i] != '"')
				{
					char c = s[i++];
					if (c != '\\') { out += c; continue; }
					if (i >= s.size()) return Fail("bad escape");
					c = s[i++];
					switch (c)
					{
					case '"': out += '"'; break;
					case '\\': out += '\\'; break;
					case '/': out += '/'; break;
					case 'n': out += '\n'; break;
					case 't': out += '\t'; break;
					case 'r': out += '\r'; break;
					case 'b': out += '\b'; break;
					case 'f': out += '\f'; break;
					case 'u':
					{
						unsigned cp = 0;
						if (!ParseHex4(cp)) return false;
						if (cp >= 0xD800u && cp <= 0xDBFFu)
						{
							if (i + 2 > s.size() || s[i] != '\\' || s[i + 1] != 'u')
								return Fail("unpaired high surrogate");
							i += 2;
							unsigned low = 0;
							if (!ParseHex4(low)) return false;
							if (low < 0xDC00u || low > 0xDFFFu)
								return Fail("invalid low surrogate");
							cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
						}
						else if (cp >= 0xDC00u && cp <= 0xDFFFu)
						{
							return Fail("unpaired low surrogate");
						}
						PutUtf8(out, cp);
						break;
					}
					default: return Fail("bad escape");
					}
				}
				if (i >= s.size()) return Fail("unterminated string");
				++i;
				return true;
			}

			bool Value(Json& v, int depth)
			{
				if (depth > 64) return Fail("nesting too deep");
				Ws();
				if (i >= s.size()) return Fail("unexpected end");
				const char c = s[i];
				if (c == '{')
				{
					v.kind = Json::Kind::Object;
					++i; Ws();
					if (i < s.size() && s[i] == '}') { ++i; return true; }
					for (;;)
					{
						Ws();
						std::string key;
						if (!String(key)) return false;
						Ws();
						if (i >= s.size() || s[i] != ':') return Fail("expected ':'");
						++i;
						Json child;
						if (!Value(child, depth + 1)) return false;
						v.fields[key] = std::move(child);
						Ws();
						if (i < s.size() && s[i] == ',') { ++i; continue; }
						if (i < s.size() && s[i] == '}') { ++i; return true; }
						return Fail("expected ',' or '}'");
					}
				}
				if (c == '[')
				{
					v.kind = Json::Kind::Array;
					++i; Ws();
					if (i < s.size() && s[i] == ']') { ++i; return true; }
					for (;;)
					{
						Json child;
						if (!Value(child, depth + 1)) return false;
						v.items.push_back(std::move(child));
						Ws();
						if (i < s.size() && s[i] == ',') { ++i; continue; }
						if (i < s.size() && s[i] == ']') { ++i; return true; }
						return Fail("expected ',' or ']'");
					}
				}
				if (c == '"') { v.kind = Json::Kind::String; return String(v.text); }
				if (s.compare(i, 4, "true") == 0) { v.kind = Json::Kind::Bool; v.boolean = true; i += 4; return true; }
				if (s.compare(i, 5, "false") == 0) { v.kind = Json::Kind::Bool; i += 5; return true; }
				if (s.compare(i, 4, "null") == 0) { i += 4; return true; }
				if (s.compare(i, 9, "-Infinity") == 0) { v.kind = Json::Kind::Number; v.text = "-Infinity"; v.number = -std::numeric_limits<double>::infinity(); i += 9; return true; }
				if (c == '-' || (c >= '0' && c <= '9'))
				{
					const size_t start = i;
					if (s[i] == '-') ++i;
					if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i])))
						return Fail("malformed number");
					if (s[i] == '0')
					{
						++i;
						if (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
							return Fail("leading zero in number");
					}
					else
					{
						while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
					}
					if (i < s.size() && s[i] == '.')
					{
						++i;
						if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i])))
							return Fail("malformed number fraction");
						while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
					}
					if (i < s.size() && (s[i] == 'e' || s[i] == 'E'))
					{
						++i;
						if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
						if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i])))
							return Fail("malformed number exponent");
						while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
					}
					v.text = s.substr(start, i - start);
					std::istringstream numIn(v.text);
					numIn.imbue(std::locale::classic());
					double dv = 0.0;
					if (!(numIn >> dv))
						return Fail("malformed number");
					v.kind = Json::Kind::Number;
					v.number = dv;
					return true;
				}
				// Python's json.dump writes NaN/Infinity for non-finite floats.
				if (s.compare(i, 3, "NaN") == 0) { v.kind = Json::Kind::Number; v.text = "NaN"; v.number = std::numeric_limits<double>::quiet_NaN(); i += 3; return true; }
				if (s.compare(i, 8, "Infinity") == 0) { v.kind = Json::Kind::Number; v.text = "Infinity"; v.number = std::numeric_limits<double>::infinity(); i += 8; return true; }
				return Fail("unexpected character");
			}
		};
	}

	// Parses `text`; on failure returns false and sets *error.
	inline bool ParseJson(const std::string& text, Json& out, std::string* error)
	{
		JsonDetail::Reader r(text);
		out = Json();
		if (!r.Value(out, 0))
		{
			if (error) *error = r.error;
			return false;
		}
		r.Ws();
		if (r.i != text.size())
		{
			if (error) *error = "trailing characters at offset " + std::to_string(r.i);
			return false;
		}
		return true;
	}
}
