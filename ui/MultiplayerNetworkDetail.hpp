/**
 * @file MultiplayerNetworkDetail.hpp
 * @brief 「网络详情」浮层的内容：本机网络与各成员的连接。技术字段只出现在这里和报错页的技术详情。
 */
#pragma once

#include "network/MultiplayerSession.hpp"

#include <QList>
#include <QWidget>

class QGridLayout;
class QLabel;
class QPushButton;

class MultiplayerNetworkDetail final : public QWidget {
    Q_OBJECT

public:
    explicit MultiplayerNetworkDetail(QWidget *parent = nullptr);
    /// 重填两张表。没有的值整行不显示。
    void setContent(const QString &coreVersion, const Network::RoomInfo &room,
                    const QList<Network::MemberInfo> &members);
    /// 底部一行说明（日志导出到哪、为什么没导出）。
    void setNote(const QString &text);

signals:
    void copyRequested();
    void exportRequested();

private:
    QGridLayout *m_local = nullptr;
    QGridLayout *m_members = nullptr;
    QWidget *m_memberBox = nullptr;
    QPushButton *m_copy = nullptr;
    QLabel *m_note = nullptr;
};
