#pragma once

#include <QHash>
#include <QMutex>
#include <QString>
#include <atomic>
#include <functional>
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
