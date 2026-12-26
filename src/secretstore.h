#pragma once

#include <QHash>
#include <QMutex>
#include <QString>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

// Where passwords and key passphrases are kept: the desktop's keyring, and
// never a file, log or journal. Each secret is filed under an account, such
// as "server:<id>:password" or "key:<path>:passphrase". Every call blocks
// (the keyring may ask to be unlocked), so none runs on the window's thread.
class SecretStore {
public:
    virtual ~SecretStore() = default;
    virtual std::optional<QString> lookup(const QString &account) = 0;
    // `label` is how the keyring lists it ("Airlift: web-01").
    virtual bool store(const QString &account, const QString &label, const QString &secret) = 0;
    virtual void remove(const QString &account) = 0;
    // The server took the secret lookup() gave for `account`. A store that
    // holds a typed secret until then (QueuedSecretStore) keeps it now.
    virtual void accepted(const QString &) {}
};

// For this session only: the tests, and the keyring's stand-in when there
// is none.
class MemorySecretStore : public SecretStore {
public:
    std::optional<QString> lookup(const QString &account) override;
    bool store(const QString &account, const QString &label, const QString &secret) override;
    void remove(const QString &account) override;

private:
    QMutex m_lock;
    QHash<QString, QString> m_secrets;
};

// The Secret Service (GNOME Keyring, KeePassXC and others), through
// libsecret. If none is running, secrets are kept in memory until Airlift
// quits, and `unavailable` is called once, from whichever thread found out.
class KeyringSecretStore : public SecretStore {
public:
    std::optional<QString> lookup(const QString &account) override;
    bool store(const QString &account, const QString &label, const QString &secret) override;
    void remove(const QString &account) override;

    std::function<void()> unavailable;

private:
    void fallBack();

    std::atomic<bool> m_missing{false};
    MemorySecretStore m_memory;
};

// Another store, written to in the background: what is on its way in (or
// out) is answered from here meanwhile, so a connection opened straight
// after the form is saved finds the secret just typed.
class QueuedSecretStore : public SecretStore {
public:
    explicit QueuedSecretStore(std::shared_ptr<SecretStore> inner) : m_inner(std::move(inner)) {}
    std::optional<QString> lookup(const QString &account) override;
    bool store(const QString &account, const QString &label, const QString &secret) override;
    void remove(const QString &account) override;
    // A password typed in the server form: lookup() answers it, but it is
    // written only once the server accepts it, and dropped by any later
    // write or removal.
    void hold(const QString &account, const QString &label, const QString &secret);
    void accepted(const QString &account) override;
    // Before the write is started; settled() once it is done. An empty
    // `secret` is a removal.
    int queue(const QString &account, std::optional<QString> secret);
    void settled(const QString &account, int ticket);

private:
    std::shared_ptr<SecretStore> m_inner;
    QMutex m_lock;
    // Account: its label and secret.
    QHash<QString, QPair<QString, QString>> m_held;
    QHash<QString, QPair<int, std::optional<QString>>> m_pending;
    int m_next = 0;
};
