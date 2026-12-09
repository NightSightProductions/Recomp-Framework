#include "json.h"
#include <cstdlib>
#include <cstring>

static const Json null_value;

const Json &Json::operator[](const char *name) const {
    for (const auto &field : fields)
        if (field.first == name)
            return field.second;
    return null_value;
}

const Json &Json::operator[](size_t index) const {
    return index < items.size() ? items[index] : null_value;
}

size_t Json::size() const {
    return kind == Array ? items.size() : fields.size();
}

std::string Json::str(const char *fallback) const {
    return kind == String ? text : fallback;
}

bool Json::truthy() const {
    switch (kind) {
    case Bool:
        return boolean;
    case Number:
        return number != 0;
    case String:
        return !text.empty();
    case Array:
    case Object:
        return true;
    case Null:
        return false;
    }
    return false;
}

namespace {

// Reads one value at a time from the text, remembering the first problem.
struct Reader {
    const std::string &text;
    size_t at = 0;
    std::string problem;

    void skip_space() {
        while (at < text.size() && strchr(" \t\r\n", text[at]))
            at++;
    }

    bool fail(const char *what) {
        if (problem.empty())
            problem = std::string(what) + " at character " + std::to_string(at);
        return false;
    }

    bool take(char expected) {
        skip_space();
        if (at < text.size() && text[at] == expected) {
            at++;
            return true;
        }
        return false;
    }

    bool word(const char *expected) {
        size_t length = strlen(expected);
        if (text.compare(at, length, expected) != 0)
            return fail("an unknown word");
        at += length;
        return true;
    }

    static void append_utf8(std::string &out, unsigned code) {
        if (code < 0x80) {
            out += (char)code;
        } else if (code < 0x800) {
            out += (char)(0xC0 | (code >> 6));
            out += (char)(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += (char)(0xE0 | (code >> 12));
            out += (char)(0x80 | ((code >> 6) & 0x3F));
            out += (char)(0x80 | (code & 0x3F));
        } else {
            out += (char)(0xF0 | (code >> 18));
            out += (char)(0x80 | ((code >> 12) & 0x3F));
            out += (char)(0x80 | ((code >> 6) & 0x3F));
            out += (char)(0x80 | (code & 0x3F));
        }
    }

    bool hex4(unsigned *code) {
        if (at + 4 > text.size())
            return fail("a short \\u escape");
        *code = (unsigned)strtoul(text.substr(at, 4).c_str(), nullptr, 16);
        at += 4;
        return true;
    }

    // A \u escape, joining a surrogate pair into one character.
    bool unicode_escape(std::string &out) {
        unsigned code;
        if (!hex4(&code))
            return false;
        if (code >= 0xD800 && code < 0xDC00 && text.compare(at, 2, "\\u") == 0) {
            at += 2;
            unsigned low;
            if (!hex4(&low))
                return false;
            code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
        }
        append_utf8(out, code);
        return true;
    }

    bool string(std::string &out) {
        if (!take('"'))
            return fail("a missing string");
        while (at < text.size() && text[at] != '"') {
            char character = text[at++];
            if (character != '\\') {
                out += character;
                continue;
            }
            if (at >= text.size())
                break;
            char escaped = text[at++];
            switch (escaped) {
            case 'n':
                out += '\n';
                break;
            case 't':
                out += '\t';
                break;
            case 'r':
                out += '\r';
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'u':
                if (!unicode_escape(out))
                    return false;
                break;
            default:   // \" \\ \/
                out += escaped;
                break;
            }
        }
        if (at >= text.size())
            return fail("an unfinished string");
        at++;
        return true;
    }

    bool array(Json &out) {
        out.kind = Json::Array;
        if (take(']'))
            return true;
        do {
            out.items.emplace_back();
            if (!value(out.items.back()))
                return false;
        } while (take(','));
        return take(']') || fail("a missing ]");
    }

    bool object(Json &out) {
        out.kind = Json::Object;
        if (take('}'))
            return true;
        do {
            std::string name;
            if (!string(name))
                return false;
            if (!take(':'))
                return fail("a missing :");
            out.fields.emplace_back(name, Json());
            if (!value(out.fields.back().second))
                return false;
        } while (take(','));
        return take('}') || fail("a missing }");
    }

    bool number(Json &out) {
        const char *start = text.c_str() + at;
        char *end = nullptr;
        out.kind = Json::Number;
        out.number = strtod(start, &end);
        if (end == start)
            return fail("an unexpected character");
        at += (size_t)(end - start);
        return true;
    }

    bool value(Json &out) {
        skip_space();
        if (at >= text.size())
            return fail("the end of the text");
        char first = text[at];
        if (first == '{') {
            at++;
            return object(out);
        }
        if (first == '[') {
            at++;
            return array(out);
        }
        if (first == '"') {
            out.kind = Json::String;
            return string(out.text);
        }
        if (first == 't' || first == 'f') {
            out.kind = Json::Bool;
            out.boolean = first == 't';
            return word(first == 't' ? "true" : "false");
        }
        if (first == 'n')
            return word("null");
        return number(out);
    }
};

}   // namespace

Json Json::parse(const std::string &text, std::string *problem) {
    Reader reader{ text };
    Json result;
    if (!reader.value(result)) {
        if (problem)
            *problem = reader.problem;
        return Json();
    }
    if (problem)
        problem->clear();
    return result;
}
