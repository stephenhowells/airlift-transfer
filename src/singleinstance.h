#pragma once

#include <QLocalServer>
#include <QObject>
#include <QStringList>

// One Airlift at a time. The first launch listens on a socket in the
// user's runtime folder; a later one hands its arguments and folder over
// and quits, and the first raises its window and opens them.
class SingleInstance : public QObject {
    Q_OBJECT

public:
    // `socket` is a path; tests pass their own.
    explicit SingleInstance(const QString &socket = {}, QObject *parent = nullptr);

    // Hands the arguments to an Airlift already running: true if one took them.
    bool handOver(const QStringList &arguments, const QString &directory);
    // Listens for later launches; false if it can't.
    bool listen();

    static QString defaultSocket();

signals:
    void launched(const QStringList &arguments, const QString &directory);

private:
    QString m_socket;
    QLocalServer m_server;
};
