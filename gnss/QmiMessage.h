/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <cstring>
#include <optional>
#include <type_traits>
#include <vector>

namespace rmx3371 {

/*
 * A message of a QMI service as it travels over QRTR: kind (1 byte), transaction, message id and
 * length (2 bytes each), then fields with type (1 byte), length (2 bytes) and value.
 * Everything is little endian, like the CPU.
 */
class QmiMessage {
  public:
    enum Kind : uint8_t { kRequest = 0, kResponse = 2, kIndication = 4 };

    explicit QmiMessage(uint16_t id) : mId(id) {}

    Kind kind() const { return mKind; }
    uint16_t id() const { return mId; }
    uint16_t transaction() const { return mTransaction; }

    QmiMessage& add(uint8_t type, const void* data, size_t size) {
        const auto* p = static_cast<const uint8_t*>(data);
        mFields.push_back({type, std::vector<uint8_t>(p, p + size)});
        return *this;
    }

    template <typename T>
    QmiMessage& add(uint8_t type, T value) {
        static_assert(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>);
        return add(type, &value, sizeof(value));
    }

    std::vector<uint8_t> serialize(uint16_t transaction) const {
        std::vector<uint8_t> out = {mKind};
        size_t length = 0;
        for (const auto& f : mFields) length += 3 + f.value.size();
        put16(out, transaction);
        put16(out, mId);
        put16(out, length);
        for (const auto& f : mFields) {
            out.push_back(f.type);
            put16(out, f.value.size());
            out.insert(out.end(), f.value.begin(), f.value.end());
        }
        return out;
    }

    static std::optional<QmiMessage> parse(const uint8_t* data, size_t size) {
        if (size < 7) return std::nullopt;
        QmiMessage m(get16(data + 3));
        m.mKind = static_cast<Kind>(data[0]);
        m.mTransaction = get16(data + 1);
        size_t end = 7 + get16(data + 5);
        if (end > size) return std::nullopt;
        for (size_t i = 7; i < end;) {
            if (i + 3 > end) return std::nullopt;
            size_t length = get16(data + i + 1);
            if (i + 3 + length > end) return std::nullopt;
            m.add(data[i], data + i + 3, length);
            i += 3 + length;
        }
        return m;
    }

    // The value of a field, or nullptr if the message doesn't have it
    const std::vector<uint8_t>* field(uint8_t type) const {
        for (const auto& f : mFields) {
            if (f.type == type) return &f.value;
        }
        return nullptr;
    }

    template <typename T>
    std::optional<T> get(uint8_t type) const {
        const auto* f = field(type);
        return f ? at<T>(*f, 0) : std::nullopt;
    }

    // A value inside a field, for lists
    template <typename T>
    static std::optional<T> at(const std::vector<uint8_t>& field, size_t offset) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (offset + sizeof(T) > field.size()) return std::nullopt;
        T value;
        memcpy(&value, field.data() + offset, sizeof(T));
        return value;
    }

  private:
    struct Field {
        uint8_t type;
        std::vector<uint8_t> value;
    };

    static uint16_t get16(const uint8_t* p) { return p[0] | p[1] << 8; }
    static void put16(std::vector<uint8_t>& out, uint16_t v) {
        out.push_back(v & 0xff);
        out.push_back(v >> 8);
    }

    Kind mKind = kRequest;
    uint16_t mId;
    uint16_t mTransaction = 0;
    std::vector<Field> mFields;
};

}  // namespace rmx3371
