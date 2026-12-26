// libsecret's GLib headers name struct fields "signals", which Qt defines.
#pragma push_macro("signals")
#undef signals
#include <libsecret/secret.h>
#pragma pop_macro("signals")

#include "secretstore.h"

std::optional<QString> MemorySecretStore::lookup(const QString &account) {
    QMutexLocker locker(&m_lock);
    const auto found = m_secrets.constFind(account);
    return found == m_secrets.cend() ? std::nullopt : std::optional<QString>(*found);
}

bool MemorySecretStore::store(const QString &account, const QString &, const QString &secret) {
    QMutexLocker locker(&m_lock);
    m_secrets.insert(account, secret);
    return true;
}

void MemorySecretStore::remove(const QString &account) {
    QMutexLocker locker(&m_lock);
    m_secrets.remove(account);
}

namespace {

const SecretSchema *schema() {
    static const SecretSchema schema = [] {
        SecretSchema value{};
        value.name = "cc.howells.Airlift.Secret";
        value.flags = SECRET_SCHEMA_NONE;
        value.attributes[0] = {"account", SECRET_SCHEMA_ATTRIBUTE_STRING};
        return value;
    }();
    return &schema;
}

// No Secret Service on the bus, or no bus at all, rather than a keyring
// that answered no (locked, or the unlock prompt dismissed).
bool missing(const GError *error) {
    return error->domain == G_DBUS_ERROR || error->domain == G_IO_ERROR;
}

} // namespace

void KeyringSecretStore::fallBack() {
    if (!m_missing.exchange(true) && unavailable)
        unavailable();
}

std::optional<QString> KeyringSecretStore::lookup(const QString &account) {
    if (m_missing)
        return m_memory.lookup(account);
    GError *error = nullptr;
    gchar *secret = secret_password_lookup_sync(schema(), nullptr, &error, "account", account.toUtf8().constData(), nullptr);
    if (error) {
        const bool gone = missing(error);
        g_error_free(error);
        if (gone)
            fallBack();
        return std::nullopt;
    }
    if (!secret)
        return std::nullopt;
    QString value = QString::fromUtf8(secret);
    secret_password_free(secret);
    return value;
}

bool KeyringSecretStore::store(const QString &account, const QString &label, const QString &secret) {
    if (!m_missing) {
        GError *error = nullptr;
        const bool stored = secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT, label.toUtf8().constData(),
                                                       secret.toUtf8().constData(), nullptr, &error, "account",
                                                       account.toUtf8().constData(), nullptr);
        if (!error)
            return stored;
        const bool gone = missing(error);
        g_error_free(error);
        if (!gone)
            return false;
        fallBack();
    }
    return m_memory.store(account, label, secret);
}

void KeyringSecretStore::remove(const QString &account) {
    m_memory.remove(account);
    if (m_missing)
        return;
    GError *error = nullptr;
    secret_password_clear_sync(schema(), nullptr, &error, "account", account.toUtf8().constData(), nullptr);
    if (error)
        g_error_free(error);
}

std::optional<QString> QueuedSecretStore::lookup(const QString &account) {
    {
        QMutexLocker locker(&m_lock);
        if (const auto held = m_held.constFind(account); held != m_held.constEnd())
            return held->second;
        if (const auto found = m_pending.constFind(account); found != m_pending.constEnd())
            return found->second;
    }
    return m_inner->lookup(account);
}

bool QueuedSecretStore::store(const QString &account, const QString &label, const QString &secret) {
    {
        QMutexLocker locker(&m_lock);
        m_held.remove(account);
    }
    return m_inner->store(account, label, secret);
}

void QueuedSecretStore::remove(const QString &account) {
    {
        QMutexLocker locker(&m_lock);
        m_held.remove(account);
    }
    m_inner->remove(account);
}

void QueuedSecretStore::hold(const QString &account, const QString &label, const QString &secret) {
    QMutexLocker locker(&m_lock);
    m_held.insert(account, {label, secret});
}

void QueuedSecretStore::accepted(const QString &account) {
    QPair<QString, QString> held;
    {
        QMutexLocker locker(&m_lock);
        if (!m_held.contains(account))
            return;
        held = m_held.take(account);
    }
    m_inner->store(account, held.first, held.second);
}

int QueuedSecretStore::queue(const QString &account, std::optional<QString> secret) {
    QMutexLocker locker(&m_lock);
    m_held.remove(account);
    m_pending.insert(account, {++m_next, std::move(secret)});
    return m_next;
}

void QueuedSecretStore::settled(const QString &account, int ticket) {
    QMutexLocker locker(&m_lock);
    // A later change to the same account is still on its way.
    if (m_pending.value(account).first == ticket)
        m_pending.remove(account);
}
