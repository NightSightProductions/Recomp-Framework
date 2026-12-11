#include "settings.h"
#include <fstream>
#include <map>

static std::string settings_path;
static std::map<std::string, std::string> values;

void settings_load(const std::string &folder) {
    settings_path = folder + "settings.txt";
    std::ifstream file(settings_path);
    std::string line;
    while (std::getline(file, line)) {
        size_t tab = line.find('\t');
        if (tab != std::string::npos)
            values[line.substr(0, tab)] = line.substr(tab + 1);
    }
}

std::string settings_get(const std::string &name, const std::string &fallback) {
    auto found = values.find(name);
    return found == values.end() ? fallback : found->second;
}

void settings_set(const std::string &name, const std::string &value) {
    if (settings_get(name, "\x01") == value)
        return;
    values[name] = value;
    std::ofstream file(settings_path, std::ios::trunc);
    for (const auto &entry : values)
        file << entry.first << '\t' << entry.second << '\n';
}
