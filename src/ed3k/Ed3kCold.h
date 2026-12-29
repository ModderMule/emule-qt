#pragma once

/// @file Ed3kCold.h
/// @brief Parts of a record that most of its kind never fill, on the heap only when set.

#include <memory>
#include <optional>
#include <utility>

namespace eMule::ed3k {

/// A T that is there only once written. Reads of a missing one see a default T and never make
/// it; a write goes through edit(), which does. A copy is a deep one.
template <typename T>
class Cold {
public:
    Cold() = default;
    Cold(std::nullopt_t) {}
    Cold(T value) : m_value(std::make_unique<T>(std::move(value))) {}
    Cold(const Cold& other) : m_value(other.m_value ? std::make_unique<T>(*other.m_value) : nullptr) {}
    Cold(Cold&&) noexcept = default;
    Cold& operator=(Cold other) noexcept
    {
        m_value = std::move(other.m_value);
        return *this;
    }
    ~Cold() = default;

    [[nodiscard]] explicit operator bool() const { return m_value != nullptr; }
    [[nodiscard]] operator std::optional<T>() const { return m_value ? std::optional<T>(*m_value) : std::nullopt; }
    [[nodiscard]] const T& operator*() const { return m_value ? *m_value : kNone; }
    [[nodiscard]] const T* operator->() const { return &**this; }

    /// To write, made when missing.
    [[nodiscard]] T& edit()
    {
        if (!m_value)
            m_value = std::make_unique<T>();
        return *m_value;
    }
    /// To write only what is there: nullptr when missing.
    [[nodiscard]] T* get() { return m_value.get(); }
    void reset() { m_value.reset(); }

private:
    static inline const T kNone{};
    std::unique_ptr<T> m_value;
};

} // namespace eMule::ed3k
