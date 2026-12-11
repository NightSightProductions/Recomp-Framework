// Just enough JSON to read what the recomp CLI prints with --json: objects, arrays, strings, numbers, true, false
// and null.
#pragma once
#include <string>
#include <utility>
#include <vector>

struct Json {
    enum Kind { Null, Bool, Number, String, Array, Object };

    Kind kind = Null;
    bool boolean = false;
    double number = 0;
    std::string text;
    std::vector<Json> items;   // an array's
    std::vector<std::pair<std::string, Json>> fields;   // an object's, in the order written

    // A field of an object, or null if there isn't one (or this isn't an object).
    const Json &operator[](const char *name) const;
    // An item of an array, or null past its end.
    const Json &operator[](size_t index) const;
    size_t size() const;

    bool is_null() const {
        return kind == Null;
    }
    // A string's text, or fallback for anything else.
    std::string str(const char *fallback = "") const;
    // A boolean's value; a non-empty string or non-zero number counts as true.
    bool truthy() const;

    // The value in text; problem gets a description if it isn't JSON.
    static Json parse(const std::string &text, std::string *problem);
};
