#pragma once

#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

class JsonObject {
public:
    void text(std::string_view key, std::string_view value) {
        field(key);
        quoted(value);
    }

    void optional_text(std::string_view key, std::string_view value) {
        if (value.empty()) null(key);
        else text(key, value);
    }

    void boolean(std::string_view key, bool value) {
        field(key);
        data_ += value ? "true" : "false";
    }

    void null(std::string_view key) {
        field(key);
        data_ += "null";
    }

    template<typename Number>
    void number(std::string_view key, Number value) {
        field(key);
        char buffer[64];
        const auto result = std::to_chars(buffer, buffer + sizeof buffer, value);
        if (std::isfinite(static_cast<double>(value)) && result.ec == std::errc{}) {
            data_.append(buffer, result.ptr);
        } else {
            data_ += "null";
        }
    }

    void object(std::string_view key, const JsonObject& value) {
        field(key);
        data_ += value.data_;
        data_ += '}';
    }

    std::string finish() const { return data_ + '}'; }

private:
    void field(std::string_view key) {
        if (data_.size() > 1) data_ += ',';
        quoted(key);
        data_ += ':';
    }

    void quoted(std::string_view value) {
        constexpr char hex[] = "0123456789abcdef";
        data_ += '"';
        for (const unsigned char ch : value) {
            if (ch == '"' || ch == '\\') {
                data_ += '\\';
                data_ += static_cast<char>(ch);
            } else if (ch < 32) {
                data_ += "\\u00";
                data_ += hex[ch >> 4];
                data_ += hex[ch & 15];
            } else {
                data_ += static_cast<char>(ch);
            }
        }
        data_ += '"';
    }

    std::string data_ = "{";
};
