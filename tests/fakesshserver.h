#pragma once

#include <QProcess>
#include <QString>
#include <QTcpServer>
#include <QTemporaryDir>

#include <libssh/callbacks.h>
#include <libssh/libssh.h>
#include <libssh/server.h>
#include <libssh/sftp.h>
#include <libssh/sftpserver.h>

#include <atomic>
#include <poll.h>
#include <thread>

// An SSH server in the test process, built on libssh's server side, for
// the sign-in methods an sshd run without root can't check: passwords and
// keyboard-interactive codes (sshd checks those through PAM). Once signed
// in, it serves SFTP with libssh's own handlers, over the real disk.
class FakeSshServer {
public:
    struct Config {
        QString password = "hunter2";
        // After the password, a second step: keyboard-interactive asking
        // for this code (two-factor).
        QString code;
        // Offers only keyboard-interactive, which asks "Password:".
        bool interactiveOnly = false;
    };

    explicit FakeSshServer(Config config) : m_config(std::move(config)) {
        QProcess::execute("ssh-keygen", {"-q", "-t", "ed25519", "-N", "", "-f", m_dir.filePath("host")});
        QTcpServer probe;
        probe.listen(QHostAddress::LocalHost, 0);
        m_port = probe.serverPort();
        probe.close();
        m_bind = ssh_bind_new();
        const unsigned int port = unsigned(m_port);
        ssh_bind_options_set(m_bind, SSH_BIND_OPTIONS_BINDADDR, "127.0.0.1");
        ssh_bind_options_set(m_bind, SSH_BIND_OPTIONS_BINDPORT, &port);
        ssh_bind_options_set(m_bind, SSH_BIND_OPTIONS_HOSTKEY, m_dir.filePath("host").toUtf8().constData());
        m_listening = ssh_bind_listen(m_bind) == SSH_OK;
        if (m_listening)
            m_thread = std::thread([this] { serve(); });
    }
    ~FakeSshServer() {
        m_stop = true;
        if (m_thread.joinable())
            m_thread.join();
        ssh_bind_free(m_bind);
    }

    bool listening() const { return m_listening; }
    int port() const { return m_port; }
    // How many password and code attempts arrived, right or wrong.
    int passwordsTried() const { return m_passwords; }
    int codesTried() const { return m_codes; }

private:
    void serve() {
        while (!m_stop) {
            pollfd watch{ssh_bind_get_fd(m_bind), POLLIN, 0};
            if (::poll(&watch, 1, 50) <= 0)
                continue;
            ssh_session session = ssh_new();
            if (ssh_bind_accept(m_bind, session) == SSH_OK && ssh_handle_key_exchange(session) == SSH_OK)
                handle(session);
            ssh_disconnect(session);
            ssh_free(session);
        }
    }

    void handle(ssh_session session) {
        const int offered = m_config.interactiveOnly ? SSH_AUTH_METHOD_INTERACTIVE : SSH_AUTH_METHOD_PASSWORD;
        ssh_set_auth_methods(session, offered);
        bool passwordDone = false, signedIn = false;
        ssh_channel channel = nullptr;
        // Sign-in, then a session channel asking for the sftp subsystem.
        while (!m_stop) {
            ssh_message message = ssh_message_get(session);
            if (!message)
                return;
            const int type = ssh_message_type(message), subtype = ssh_message_subtype(message);
            bool replied = false;
            if (type == SSH_REQUEST_AUTH && !signedIn) {
                if (subtype == SSH_AUTH_METHOD_PASSWORD && !m_config.interactiveOnly) {
                    ++m_passwords;
                    if (QString::fromUtf8(ssh_message_auth_password(message)) == m_config.password) {
                        passwordDone = true;
                        if (m_config.code.isEmpty()) {
                            signedIn = true;
                            ssh_message_auth_reply_success(message, 0);
                        } else {
                            ssh_message_auth_set_methods(message, SSH_AUTH_METHOD_INTERACTIVE);
                            ssh_message_auth_reply_success(message, 1);
                        }
                        replied = true;
                    }
                } else if (subtype == SSH_AUTH_METHOD_INTERACTIVE && (passwordDone || m_config.interactiveOnly)) {
                    const bool askingPassword = m_config.interactiveOnly && !passwordDone;
                    if (!ssh_message_auth_kbdint_is_response(message)) {
                        const char *prompts[] = {askingPassword ? "Password: " : "Verification code: "};
                        char echo[] = {0};
                        ssh_message_auth_interactive_request(message, askingPassword ? "" : "Two-step verification",
                                                             askingPassword ? "" : "Open your authenticator app.", 1, prompts, echo);
                        replied = true;
                    } else {
                        const QString answer = QString::fromUtf8(ssh_userauth_kbdint_getanswer(session, 0));
                        if (askingPassword) {
                            ++m_passwords;
                            if (answer == m_config.password) {
                                passwordDone = true;
                                signedIn = m_config.code.isEmpty();
                                ssh_message_auth_reply_success(message, signedIn ? 0 : 1);
                                replied = true;
                            }
                        } else {
                            ++m_codes;
                            if (answer == m_config.code) {
                                signedIn = true;
                                ssh_message_auth_reply_success(message, 0);
                                replied = true;
                            }
                        }
                    }
                }
                if (!replied)
                    ssh_message_auth_set_methods(message, passwordDone ? SSH_AUTH_METHOD_INTERACTIVE : offered);
            } else if (type == SSH_REQUEST_CHANNEL_OPEN && subtype == SSH_CHANNEL_SESSION && signedIn && !channel) {
                channel = ssh_message_channel_request_open_reply_accept(message);
                replied = channel != nullptr;
            } else if (type == SSH_REQUEST_CHANNEL && subtype == SSH_CHANNEL_REQUEST_SUBSYSTEM && channel
                       && qstrcmp(ssh_message_channel_request_subsystem(message), "sftp") == 0) {
                ssh_message_channel_request_reply_success(message);
                ssh_message_free(message);
                break;
            }
            if (!replied)
                ssh_message_reply_default(message);
            ssh_message_free(message);
        }
        if (!channel || m_stop)
            return;

        sftp_session sftp = sftp_server_new(session, channel);
        ssh_channel_callbacks_struct callbacks{};
        callbacks.userdata = &sftp;
        callbacks.channel_data_function = sftp_channel_default_data_callback;
        ssh_callbacks_init(&callbacks);
        ssh_set_channel_callbacks(channel, &callbacks);
        ssh_event event = ssh_event_new();
        ssh_event_add_session(event, session);
        while (!m_stop && ssh_channel_is_open(channel) && !ssh_channel_is_eof(channel))
            if (ssh_event_dopoll(event, 50) == SSH_ERROR)
                break;
        ssh_event_remove_session(event, session);
        ssh_event_free(event);
        sftp_server_free(sftp);
        ssh_channel_free(channel);
    }

    Config m_config;
    QTemporaryDir m_dir;
    int m_port = 0;
    ssh_bind m_bind = nullptr;
    bool m_listening = false;
    std::atomic<bool> m_stop{false};
    std::atomic<int> m_passwords{0}, m_codes{0};
    std::thread m_thread;
};
