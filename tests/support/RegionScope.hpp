#pragma once

#include "util/RegionPolicy.hpp"

#include <atomic>

// 仅测试目标链接此实现。既有用例固定在大陆，按作用域切换时工作线程也能看到相同策略。
class RegionScope {
public:
    explicit RegionScope(QStringView country)
        : m_previous(s_restricted.exchange(RegionPolicy::restrictedFor(country))) {}
    ~RegionScope() { s_restricted.store(m_previous); }
    RegionScope(const RegionScope &) = delete;
    RegionScope &operator=(const RegionScope &) = delete;

private:
    friend bool RegionPolicy::restricted();
    inline static std::atomic_bool s_restricted{false};
    bool m_previous;
};
