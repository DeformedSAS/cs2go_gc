#pragma once

// tiny json reader, just enough for game state integration payloads.
// no exceptions (the project builds without them), depth limited,
// returns false on malformed input instead of asserting

class JsonValue
{
public:
    enum class Type
    {
        Null,
        Bool,
        Number,
        String,
        Object,
        Array
    };

    Type GetType() const { return m_type; }

    bool IsObject() const { return m_type == Type::Object; }

    // object member lookup, null if not an object or key is missing
    const JsonValue *Get(std::string_view key) const
    {
        if (m_type != Type::Object)
        {
            return nullptr;
        }

        for (size_t i = 0; i < m_keys.size(); i++)
        {
            if (m_keys[i] == key)
            {
                return &m_values[i];
            }
        }

        return nullptr;
    }

    // nested object member lookup, e.g. Path({ "map", "team_ct", "score" })
    const JsonValue *Path(std::initializer_list<std::string_view> keys) const
    {
        const JsonValue *value = this;
        for (std::string_view key : keys)
        {
            value = value->Get(key);
            if (!value)
            {
                return nullptr;
            }
        }

        return value;
    }

    std::string AsString(std::string_view fallback = {}) const
    {
        if (m_type == Type::String)
        {
            return m_string;
        }

        return std::string{ fallback };
    }

    // gsi sends some numbers as numbers and some as strings, accept both
    int AsInt(int fallback = 0) const
    {
        if (m_type == Type::Number)
        {
            return static_cast<int>(m_number);
        }

        if (m_type == Type::String)
        {
            int value;
            if (std::from_chars(m_string.data(), m_string.data() + m_string.size(), value).ec == std::errc{})
            {
                return value;
            }
        }

        return fallback;
    }

private:
    friend class JsonParser;

    Type m_type{ Type::Null };
    bool m_bool{};
    double m_number{};
    std::string m_string;
    std::vector<std::string> m_keys;
    std::vector<JsonValue> m_values; // array items or object values
};

class JsonParser
{
public:
    static bool Parse(std::string_view text, JsonValue &out)
    {
        JsonParser parser{ text };
        parser.SkipWhitespace();
        if (!parser.ParseValue(out, 0))
        {
            return false;
        }

        parser.SkipWhitespace();
        return parser.m_pos == parser.m_text.size();
    }

private:
    static constexpr int MaxDepth = 32;

    explicit JsonParser(std::string_view text)
        : m_text{ text }
    {
    }

    bool AtEnd() const { return m_pos >= m_text.size(); }
    char Peek() const { return m_text[m_pos]; }

    void SkipWhitespace()
    {
        while (!AtEnd() && (Peek() == ' ' || Peek() == '\t' || Peek() == '\r' || Peek() == '\n'))
        {
            m_pos++;
        }
    }

    bool Consume(std::string_view literal)
    {
        if (m_text.substr(m_pos, literal.size()) == literal)
        {
            m_pos += literal.size();
            return true;
        }

        return false;
    }

    bool ParseValue(JsonValue &out, int depth)
    {
        if (depth > MaxDepth || AtEnd())
        {
            return false;
        }

        switch (Peek())
        {
        case '{':
            return ParseObject(out, depth);

        case '[':
            return ParseArray(out, depth);

        case '"':
            out.m_type = JsonValue::Type::String;
            return ParseString(out.m_string);

        case 't':
            out.m_type = JsonValue::Type::Bool;
            out.m_bool = true;
            return Consume("true");

        case 'f':
            out.m_type = JsonValue::Type::Bool;
            out.m_bool = false;
            return Consume("false");

        case 'n':
            out.m_type = JsonValue::Type::Null;
            return Consume("null");

        default:
            return ParseNumber(out);
        }
    }

    bool ParseNumber(JsonValue &out)
    {
        size_t start = m_pos;
        while (!AtEnd())
        {
            char c = Peek();
            if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E')
            {
                m_pos++;
            }
            else
            {
                break;
            }
        }

        if (m_pos == start)
        {
            return false;
        }

        std::string temp{ m_text.substr(start, m_pos - start) };
        char *end = nullptr;
        double value = strtod(temp.c_str(), &end);
        if (end != temp.c_str() + temp.size())
        {
            return false;
        }

        out.m_type = JsonValue::Type::Number;
        out.m_number = value;
        return true;
    }

    static void AppendUtf8(std::string &s, uint32_t cp)
    {
        if (cp < 0x80)
        {
            s += static_cast<char>(cp);
        }
        else if (cp < 0x800)
        {
            s += static_cast<char>(0xC0 | (cp >> 6));
            s += static_cast<char>(0x80 | (cp & 0x3F));
        }
        else if (cp < 0x10000)
        {
            s += static_cast<char>(0xE0 | (cp >> 12));
            s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            s += static_cast<char>(0x80 | (cp & 0x3F));
        }
        else
        {
            s += static_cast<char>(0xF0 | (cp >> 18));
            s += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            s += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool ParseHex4(uint32_t &value)
    {
        if (m_pos + 4 > m_text.size())
        {
            return false;
        }

        value = 0;
        for (int i = 0; i < 4; i++)
        {
            char c = m_text[m_pos++];
            value <<= 4;
            if (c >= '0' && c <= '9')
                value |= c - '0';
            else if (c >= 'a' && c <= 'f')
                value |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F')
                value |= c - 'A' + 10;
            else
                return false;
        }

        return true;
    }

    bool ParseString(std::string &out)
    {
        // opening quote
        m_pos++;
        out.clear();

        while (!AtEnd())
        {
            char c = m_text[m_pos++];
            if (c == '"')
            {
                return true;
            }

            if (static_cast<unsigned char>(c) < 0x20)
            {
                return false;
            }

            if (c != '\\')
            {
                out += c;
                continue;
            }

            if (AtEnd())
            {
                return false;
            }

            char e = m_text[m_pos++];
            switch (e)
            {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u':
            {
                uint32_t cp;
                if (!ParseHex4(cp))
                {
                    return false;
                }

                // surrogate pair
                if (cp >= 0xD800 && cp <= 0xDBFF)
                {
                    uint32_t low;
                    if (!Consume("\\u") || !ParseHex4(low) || low < 0xDC00 || low > 0xDFFF)
                    {
                        return false;
                    }

                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                }

                AppendUtf8(out, cp);
                break;
            }

            default:
                return false;
            }
        }

        // unterminated
        return false;
    }

    bool ParseArray(JsonValue &out, int depth)
    {
        out.m_type = JsonValue::Type::Array;
        m_pos++; // [
        SkipWhitespace();

        if (!AtEnd() && Peek() == ']')
        {
            m_pos++;
            return true;
        }

        for (;;)
        {
            SkipWhitespace();
            JsonValue item;
            if (!ParseValue(item, depth + 1))
            {
                return false;
            }

            out.m_values.push_back(std::move(item));

            SkipWhitespace();
            if (AtEnd())
            {
                return false;
            }

            char c = m_text[m_pos++];
            if (c == ']')
            {
                return true;
            }

            if (c != ',')
            {
                return false;
            }
        }
    }

    bool ParseObject(JsonValue &out, int depth)
    {
        out.m_type = JsonValue::Type::Object;
        m_pos++; // {
        SkipWhitespace();

        if (!AtEnd() && Peek() == '}')
        {
            m_pos++;
            return true;
        }

        for (;;)
        {
            SkipWhitespace();
            if (AtEnd() || Peek() != '"')
            {
                return false;
            }

            std::string key;
            if (!ParseString(key))
            {
                return false;
            }

            SkipWhitespace();
            if (AtEnd() || m_text[m_pos++] != ':')
            {
                return false;
            }

            SkipWhitespace();
            JsonValue value;
            if (!ParseValue(value, depth + 1))
            {
                return false;
            }

            out.m_keys.push_back(std::move(key));
            out.m_values.push_back(std::move(value));

            SkipWhitespace();
            if (AtEnd())
            {
                return false;
            }

            char c = m_text[m_pos++];
            if (c == '}')
            {
                return true;
            }

            if (c != ',')
            {
                return false;
            }
        }
    }

    std::string_view m_text;
    size_t m_pos{};
};

// escapes a string for embedding in a json document (without the surrounding quotes)
inline std::string JsonEscape(std::string_view in)
{
    std::string out;
    out.reserve(in.size() + 8);

    for (char c : in)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
            {
                out += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
            }
            else
            {
                out += c;
            }
            break;
        }
    }

    return out;
}
