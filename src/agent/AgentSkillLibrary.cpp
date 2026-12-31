/**
 * @file AgentSkillLibrary.cpp
 * @brief skill 文件头解析、注册表、索引与自动附上（见 .hpp）。
 */

#include "AgentSkillLibrary.hpp"

#include "AgentPromptLibrary.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QHash>
#include <QList>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QStringList>

namespace {

constexpr char kDefaultRoot[] = ":/agent/skills";

QString &rootStorage() {
    static QString root = QString::fromLatin1(kDefaultRoot);
    return root;
}

QMutex &registryMutex() {
    static QMutex mutex;
    return mutex;
}

/// 注册表缓存：`registeredIds()` 在 `AgentToolRegistry::builtins()` 里会被反复调，
/// 每次都扫目录太浪费。按根目录缓存，测试换根目录时清掉。
QHash<QString, QStringList> &registryCache() {
    static QHash<QString, QStringList> cache;
    return cache;
}

/// 文件头三行 + 一个空行；正文从第 5 行开始。@p text 是 `AgentPromptLibrary` 归一化后的全文。
bool parseHeader(const QString &text, const QString &expectedId, AgentSkillDoc *doc,
                 QString *problem) {
    const QStringList lines = text.split(QLatin1Char('\n'));
    if (lines.size() < 5) {
        *problem = QCoreApplication::translate(
                       "AgentSkillLibrary",
                       "skill 文件头不完整（需要 id / when / version 三行加一个空行）：%1")
                       .arg(expectedId);
        return false;
    }
    if (!lines.at(0).startsWith(QStringLiteral("id: "))) {
        *problem = QCoreApplication::translate("AgentSkillLibrary", "skill 文件头第一行必须是 `id: <id>`：%1").arg(expectedId);
        return false;
    }
    const QString headerId = lines.at(0).mid(4).trimmed();
    if (!AgentPromptLibrary::validId(headerId)) {
        *problem = QCoreApplication::translate("AgentSkillLibrary", "skill 文件头 id 不合法：%1").arg(headerId);
        return false;
    }
    if (headerId != expectedId) {
        *problem = QCoreApplication::translate("AgentSkillLibrary", "skill 文件头 id（%1）与文件名（%2）不一致").arg(headerId, expectedId);
        return false;
    }
    if (!lines.at(1).startsWith(QStringLiteral("when: "))) {
        *problem = QCoreApplication::translate("AgentSkillLibrary", "skill 文件头第二行必须是 `when: <一句话>`：%1").arg(expectedId);
        return false;
    }
    const QString when = lines.at(1).mid(6).trimmed();
    if (when.isEmpty()) {
        *problem = QCoreApplication::translate("AgentSkillLibrary", "skill 的 when 不能为空：%1").arg(expectedId);
        return false;
    }
    if (!lines.at(2).startsWith(QStringLiteral("version: "))) {
        *problem = QCoreApplication::translate("AgentSkillLibrary", "skill 文件头第三行必须是 `version: <正整数>`：%1").arg(expectedId);
        return false;
    }
    const QString versionText = lines.at(2).mid(9).trimmed();
    bool versionOk = false;
    const int version = versionText.toInt(&versionOk);
    if (!versionOk || version <= 0 || versionText != QString::number(version)) {
        *problem = QCoreApplication::translate("AgentSkillLibrary", "skill 的 version 必须是正整数：%1（%2）")
                       .arg(expectedId, versionText);
        return false;
    }
    if (!lines.at(3).isEmpty()) {
        *problem = QCoreApplication::translate("AgentSkillLibrary", "skill 文件头之后必须是一个空行：%1").arg(expectedId);
        return false;
    }
    const QString body = lines.mid(4).join(QLatin1Char('\n')).trimmed();
    if (body.isEmpty()) {
        *problem = QCoreApplication::translate("AgentSkillLibrary", "skill 正文为空：%1").arg(expectedId);
        return false;
    }
    doc->id = headerId;
    doc->when = when;
    doc->version = version;
    doc->text = body;
    return true;
}

/// 两个 attach 函数共用：跳过已加载的、加载失败的，返回真的能附上的文档。
QList<AgentSkillDoc> docsToAttach(const QStringList &ids, const AgentRepairState::State *state) {
    QList<AgentSkillDoc> docs;
    QStringList seen;
    for (const QString &id : ids) {
        if (id.isEmpty() || seen.contains(id)) continue;
        if (state != nullptr && state->loadedSkills.contains(id)) continue;
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(id, &problem);
        if (!doc.ok()) continue;
        seen.append(doc.id);
        docs.append(doc);
    }
    return docs;
}

void markLoaded(const QList<AgentSkillDoc> &docs, AgentRepairState::State *state) {
    if (state == nullptr) return;
    for (const AgentSkillDoc &doc : docs) {
        if (!state->loadedSkills.contains(doc.id)) state->loadedSkills.append(doc.id);
    }
}

}  // namespace

int AgentSkillLibrary::maxSkillBytes() { return AgentPromptLibrary::maxSkillPromptBytes(); }

QString AgentSkillLibrary::resourceRoot() {
    QMutexLocker locker(&registryMutex());
    return rootStorage();
}

void AgentSkillLibrary::setResourceRootForTest(const QString &root) {
    QMutexLocker locker(&registryMutex());
    rootStorage() = root.isEmpty() ? QString::fromLatin1(kDefaultRoot) : root;
    registryCache().clear();
}

void AgentSkillLibrary::resetResourceRoot() {
    setResourceRootForTest(QString::fromLatin1(kDefaultRoot));
}

QStringList AgentSkillLibrary::registeredIds() {
    AgentPromptLibrary::ensureResources();
    const QString root = resourceRoot();
    {
        QMutexLocker locker(&registryMutex());
        const auto cached = registryCache().constFind(root);
        if (cached != registryCache().constEnd()) return cached.value();
    }

    QStringList ids;
    const QDir dir(root);
    const QStringList names = dir.entryList(QStringList{QStringLiteral("*.md")}, QDir::Files, QDir::Name);
    for (const QString &name : names) {
        const QString id = name.left(name.size() - 3);
        if (id.compare(QStringLiteral("README"), Qt::CaseInsensitive) == 0) continue;
        if (!AgentPromptLibrary::validId(id)) continue;
        ids.append(id);
    }
    {
        QMutexLocker locker(&registryMutex());
        registryCache().insert(root, ids);
    }
    return ids;
}

QString AgentSkillLibrary::resourcePath(const QString &id) {
    if (!AgentPromptLibrary::validId(id)) return {};
    return resourceRoot() + QLatin1Char('/') + id + QStringLiteral(".md");
}

AgentSkillDoc AgentSkillLibrary::load(const QString &id, QString *problem) {
    if (problem != nullptr) problem->clear();
    AgentSkillDoc doc;
    QString localProblem;
    if (!AgentPromptLibrary::validId(id)) {
        localProblem = QCoreApplication::translate("AgentSkillLibrary", "skill id 不合法：%1").arg(id);
    } else {
        const AgentPrompt prompt =
            AgentPromptLibrary::loadResource(resourcePath(id), maxSkillBytes(), &localProblem);
        if (localProblem.isEmpty()) {
            doc.hash = prompt.hash;
            if (!parseHeader(prompt.text, id, &doc, &localProblem)) doc = AgentSkillDoc{};
        }
    }
    if (!localProblem.isEmpty()) {
        doc = AgentSkillDoc{};
        doc.id = id;
        doc.problem = localProblem;
        if (problem != nullptr) *problem = localProblem;
        return doc;
    }
    return doc;
}

QString AgentSkillLibrary::indexText() {
    QStringList lines;
    lines.append(QStringLiteral("## Skills"));
    lines.append(QStringLiteral(
        "Built-in playbooks. Load one with `skill.load` before acting on that kind of task. "
        "The launcher may already have attached one (under an \"Attached skill:\" heading); "
        "do not load it again."));
    for (const QString &id : registeredIds()) {
        QString problem;
        const AgentSkillDoc doc = load(id, &problem);
        if (!doc.ok()) continue;
        lines.append(QStringLiteral("- %1: %2").arg(doc.id, doc.when));
    }
    // 只有标题没有条目 = 没有可用的 skill：不往系统提示里注入一段空索引。
    if (lines.size() <= 2) return {};
    return lines.join(QLatin1Char('\n'));
}

QString AgentSkillLibrary::attachedBlock(const QString &id, int version, const QString &text) {
    return QStringLiteral("Attached skill: %1 (v%2)\n%3").arg(id).arg(version).arg(text);
}

QList<QPair<QString, QString>> AgentSkillLibrary::attachedBlocksIn(const QString &text) {
    static const QRegularExpression header(
        QStringLiteral("^Attached skill: ([a-z0-9_-]+) \\(v[0-9]+\\)$"),
        QRegularExpression::MultilineOption);
    QList<QRegularExpressionMatch> matches;
    for (auto it = header.globalMatch(text); it.hasNext();) matches.append(it.next());
    QList<QPair<QString, QString>> blocks;
    for (qsizetype i = 0; i < matches.size(); ++i) {
        const qsizetype from = matches.at(i).capturedStart();
        const qsizetype to = i + 1 < matches.size() ? matches.at(i + 1).capturedStart() : text.size();
        QString block = text.mid(from, to - from);
        while (block.endsWith(QLatin1Char('\n'))) block.chop(1);  // 块与块之间的空行不算正文
        blocks.append({matches.at(i).captured(1), block});
    }
    return blocks;
}

QStringList AgentSkillLibrary::attachSkillsToUserMessage(Agent::Message *message,
                                                         const QStringList &ids,
                                                         AgentRepairState::State *state) {
    QStringList attached;
    if (message == nullptr) return attached;
    const QList<AgentSkillDoc> docs = docsToAttach(ids, state);
    if (docs.isEmpty()) return attached;
    QStringList blocks;
    for (const AgentSkillDoc &doc : docs) {
        blocks.append(attachedBlock(doc.id, doc.version, doc.text));
        attached.append(doc.id);
    }
    const QString text = blocks.join(QStringLiteral("\n\n"));
    message->modelContext = message->modelContext.isEmpty()
                                ? text
                                : message->modelContext + QStringLiteral("\n\n") + text;
    markLoaded(docs, state);
    return attached;
}

QStringList AgentSkillLibrary::attachSkillsToToolResult(AgentToolResult *result,
                                                        const QStringList &ids,
                                                        AgentRepairState::State *state) {
    QStringList attached;
    if (result == nullptr) return attached;
    const QList<AgentSkillDoc> docs = docsToAttach(ids, state);
    if (docs.isEmpty()) return attached;
    QStringList blocks;
    for (const AgentSkillDoc &doc : docs) {
        blocks.append(attachedBlock(doc.id, doc.version, doc.text));
        attached.append(doc.id);
    }
    const QString text = blocks.join(QStringLiteral("\n\n"));
    result->attachedSkills = result->attachedSkills.isEmpty()
                                 ? text
                                 : result->attachedSkills + QStringLiteral("\n\n") + text;
    markLoaded(docs, state);
    return attached;
}
