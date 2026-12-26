#pragma once

#include <QHash>
#include <QMutex>
#include <QObject>
#include <QVariantMap>
#include <QWaitCondition>

#include "filesystem.h"

// Lets a connection's worker ask the person something while it signs in
// (whether to trust a host key, a password, a code) and wait for the
// answer. The window shows one question at a time, oldest first. A worker
// that is cancelled stops waiting at once, and its question goes away.
// Answers can hold secrets: they are never logged or kept here once taken.
class Prompter : public QObject {
    Q_OBJECT
    // The question on screen: {id, kind, title, message, fingerprint,
    // fields: [{label, hidden}], remember}, or empty.
    Q_PROPERTY(QVariantMap current READ current NOTIFY currentChanged)

public:
    struct Field {
        QString label;
        // Typed without showing (a password), or shown (a user name).
        bool hidden = true;
    };
    struct Question {
        enum Kind { HostKey, Secret };
        Kind kind = Secret;
        QString title, message;
        // HostKey only: "SHA256:…" and the key type, such as "ED25519".
        QString fingerprint;
        QList<Field> fields;
        // Offer to keep what is typed in the keyring.
        bool offerRemember = false;
        // The button's word, when it isn't Sign In.
        QString action;
    };
    struct Answer {
        bool accepted = false;
        QStringList values;
        bool remember = false;
    };

    explicit Prompter(QObject *parent = nullptr) : QObject(parent) {}

    // From a worker thread only; blocks until answered or `token` stops.
    Answer ask(const Question &question, const CancelToken &token);

    QVariantMap current() const { return m_queue.isEmpty() ? QVariantMap() : m_queue.first(); }
    // From the window: `accepted` false declines.
    Q_INVOKABLE void answer(int id, bool accepted, const QStringList &values = {}, bool remember = false);

signals:
    void currentChanged();

private:
    void enqueue(const QVariantMap &question);
    void withdraw(int id);
    void dequeue(int id);

    // Window side, on this object's thread.
    QList<QVariantMap> m_queue;
    // Shared with the workers.
    QMutex m_lock;
    QWaitCondition m_answered;
    QHash<int, Answer> m_answers;
    int m_next = 0;
};
