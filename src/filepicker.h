// Adapted from Omacut's file picker interface (https://github.com/omacom/omacut).

#pragma once

#include <QObject>
#include <QUrl>

class FilePicker : public QObject {
    Q_OBJECT

public:
    explicit FilePicker(QObject *parent = nullptr) : QObject(parent) {}
    ~FilePicker() override = default;

    virtual void openDirectory(const QString &initialFolder = {}) = 0;

signals:
    void directorySelected(const QString &path);
    void failed(const QString &message);
};
