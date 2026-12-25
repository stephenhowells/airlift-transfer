#pragma once

#include <QObject>
#include <QUrl>

// The desktop's file chooser, for picking a key file to sign in with. The
// app uses the XDG desktop portal (PortalFilePicker); tests can inject a fake.
class FilePicker : public QObject {
    Q_OBJECT

public:
    explicit FilePicker(QObject *parent = nullptr) : QObject(parent) {}
    virtual ~FilePicker() = default;

    virtual void openKeyFile() = 0;

signals:
    void openSelected(const QUrl &url);
    void failed(const QString &message);
};
