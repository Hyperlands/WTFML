/**
 * @file FabricVersionDeclaration.hpp
 * @brief Fabric 扩展语义版本范围，包含空预发布下界；不用于 Maven 区间。
 *
 * 实现已经并进 `ModVersionDeclaration`（与求解器、依赖图、兼容性分析共用同一份比较器），
 * 这里只保留旧接口名给调用方与测试。
 */
#pragma once
#include "ModVersionDeclaration.hpp"

namespace FabricVersionDeclaration {
using Match = ModVersionDeclaration::Match;
using Version = ModVersionDeclaration::Version;

inline std::optional<Version> parse(const QString &text) {
    return ModVersionDeclaration::parseVersion(text);
}
inline int compare(const Version &a, const Version &b) {
    return ModVersionDeclaration::compareVersions(a, b);
}
inline Match predicate(const QString &rule, const QString &target) {
    return ModVersionDeclaration::matches(QJsonValue(rule), target,
                                           ModVersionDeclaration::Syntax::Fabric);
}
inline Match matches(const QJsonValue &rule, const QString &target) {
    return ModVersionDeclaration::matches(rule, target,
                                           ModVersionDeclaration::Syntax::Fabric);
}
}
