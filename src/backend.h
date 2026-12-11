#pragma once

#include <QObject>
#include <QProcess>
#include <QStringList>
#include <QTimer>
#include <QVariantList>

// Polls nvidia-smi once a second and exposes the parsed rows. The user
// explicitly wanted `watch -n 1 nvidia-smi ...`, so polling is the job here:
// skipping a tick while the last call is still running keeps it bounded.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList gpus READ gpus NOTIFY gpusChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
    Q_PROPERTY(QString lastUpdated READ lastUpdated NOTIFY lastUpdatedChanged)
    Q_PROPERTY(bool paused READ paused WRITE setPaused NOTIFY pausedChanged)

public:
    explicit Backend(QObject *parent = nullptr);
    ~Backend() override;

    QVariantList gpus() const { return m_gpus; }
    QString error() const { return m_error; }
    QString lastUpdated() const { return m_lastUpdated; }
    bool paused() const { return m_paused; }
    void setPaused(bool paused);

    // Tests inject a fake nvidia-smi. Call before start().
    void setCommand(const QString &program, const QStringList &args);

    // The periodic poll is off until start(); keeps construction cheap for tests.
    Q_INVOKABLE void start();
    Q_INVOKABLE void primaryAction(); // toggles paused
    Q_INVOKABLE void refreshNow();

    // Exposed so tests can check the parser without a subprocess.
    static QVariantList parseCsv(const QString &csv, QString *error = nullptr);

signals:
    void gpusChanged();
    void errorChanged();
    void lastUpdatedChanged();
    void pausedChanged();

private:
    void poll();
    void onFinished(int code, QProcess::ExitStatus status);

    QString m_program;
    QStringList m_args;
    QVariantList m_gpus;
    QString m_error;
    QString m_lastUpdated;
    bool m_paused = false;
    QTimer m_timer;
    QProcess m_process;
};
