#pragma once

#include <QMetaType>
#include <QObject>
#include <QString>

// What went wrong with a request, as one value rather than a string: its
// kind, a plain sentence that names the thing and the remedy, the raw
// message from the system or the server (shown behind Show details), and
// whether trying again could help. A default FsError is no error.
class FsError {
    Q_GADGET
    Q_PROPERTY(bool failed READ failed CONSTANT)
    Q_PROPERTY(int kind READ kindValue CONSTANT)
    Q_PROPERTY(QString message MEMBER message CONSTANT)
    Q_PROPERTY(QString detail MEMBER detail CONSTANT)
    Q_PROPERTY(bool retryable MEMBER retryable CONSTANT)

public:
    // Every protocol's failures fall into these, so the UI and the
    // transfer engine decide by kind, never by protocol.
    enum Kind {
        None,
        Cancelled,
        NotFound,
        Exists,
        NotAFolder,
        PermissionDenied,
        NameRejected,
        DiskFull,
        Quota,
        NotSupported,
        Network,
        Timeout,
        Throttled,
        ServerError,
        Protocol,
        AuthFailed,
        HostKeyUnknown,
        HostKeyChanged,
        CertificateUntrusted,
        TooManyConnections,
        SourceChanged,
        Integrity,
        Conflict,
        Other,
    };
    Q_ENUM(Kind)

    // A dropped connection or a busy server may answer next time; a refused
    // login, a full disk or a denied permission won't.
    static bool retryableKind(Kind kind) {
        return kind == Network || kind == Timeout || kind == Throttled || kind == ServerError;
    }

    FsError() = default;
    FsError(Kind kind, QString message, QString detail = {})
        : kind(kind), message(std::move(message)), detail(std::move(detail)), retryable(retryableKind(kind)) {}

    bool failed() const { return kind != None; }
    int kindValue() const { return kind; }
    bool operator==(const FsError &other) const {
        return kind == other.kind && message == other.message && detail == other.detail && retryable == other.retryable;
    }
    bool operator!=(const FsError &other) const { return !(*this == other); }

    Kind kind = None;
    QString message;
    QString detail;
    bool retryable = false;
};

Q_DECLARE_METATYPE(FsError)
