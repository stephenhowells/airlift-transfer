#include "prompter.h"

#include <QThread>
#include <QVariantList>

Prompter::Answer Prompter::ask(const Question &question, const CancelToken &token) {
    Q_ASSERT(QThread::currentThread() != thread());
    QVariantList fields;
    for (const Field &field : question.fields)
        fields << QVariantMap{{"label", field.label}, {"hidden", field.hidden}};
    int id;
    {
        QMutexLocker locker(&m_lock);
        id = ++m_next;
    }
    const QVariantMap shown{{"id", id},
                            {"kind", question.kind == Question::HostKey ? "hostKey" : "secret"},
                            {"title", question.title},
                            {"message", question.message},
                            {"fingerprint", question.fingerprint},
                            {"fields", fields},
                            {"remember", question.offerRemember},
                            {"action", question.action}};
    QMetaObject::invokeMethod(this, [this, shown] { enqueue(shown); }, Qt::QueuedConnection);

    QMutexLocker locker(&m_lock);
    // Woken by an answer, or every so often to see if the request stopped:
    // a cancel token is an atomic, not a signal, so nothing wakes us for it.
    while (!m_answers.contains(id)) {
        if (token.stopped()) {
            locker.unlock();
            QMetaObject::invokeMethod(this, [this, id] { withdraw(id); }, Qt::QueuedConnection);
            return {};
        }
        m_answered.wait(&m_lock, 100);
    }
    return m_answers.take(id);
}

void Prompter::enqueue(const QVariantMap &question) {
    m_queue << question;
    if (m_queue.size() == 1)
        emit currentChanged();
}

// A worker that stopped waiting: its question goes, and so does any answer
// that arrived meanwhile, which may hold a password.
void Prompter::withdraw(int id) {
    {
        QMutexLocker locker(&m_lock);
        m_answers.remove(id);
    }
    dequeue(id);
}

void Prompter::dequeue(int id) {
    const bool shown = !m_queue.isEmpty() && m_queue.first().value("id").toInt() == id;
    m_queue.removeIf([id](const QVariantMap &question) { return question.value("id").toInt() == id; });
    if (shown)
        emit currentChanged();
}

void Prompter::answer(int id, bool accepted, const QStringList &values, bool remember) {
    if (std::none_of(m_queue.cbegin(), m_queue.cend(), [id](const QVariantMap &q) { return q.value("id").toInt() == id; }))
        return;
    {
        QMutexLocker locker(&m_lock);
        m_answers.insert(id, Answer{accepted, accepted ? values : QStringList(), accepted && remember});
    }
    m_answered.wakeAll();
    dequeue(id);
}
