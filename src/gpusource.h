#pragma once

#include <QDateTime>
#include <QObject>
#include <QProcess>
#include <QStringList>
#include <QTimer>
#include <QVariantList>

// One pollable source of nvidia-smi rows: the local nvidia-smi, or an
// `ssh <alias> nvidia-smi ...` to another host. Backend owns a list of
// these and merges their rows; each keeps its own subprocess, timer, and
// reachability state so a flaky remote can't stall the whole view.
class GpuSource : public QObject {
    Q_OBJECT
public:
    enum Status { Pending, Polling, Ok, Offline };
    Q_ENUM(Status)

    explicit GpuSource(QObject *parent = nullptr);
    ~GpuSource() override;

    QString id() const { return m_id; }
    QString displayName() const { return m_displayName; }
    bool isLocal() const { return m_isLocal; }
    QString sshAlias() const { return m_sshAlias; }
    QVariantList rows() const { return m_rows; }
    Status status() const { return m_status; }
    QString lastError() const { return m_lastError; }
    qint64 lastUpdatedMs() const { return m_lastUpdatedMs; }

    // Local nvidia-smi.
    void configureLocal(const QStringList &queryArgs);
    // `ssh -o BatchMode=yes -o ConnectTimeout=5 <alias> nvidia-smi <query>`.
    void configureSsh(const QString &alias, const QStringList &queryArgs);
    // Direct override, used by the test suite.
    void setCommand(const QString &program, const QStringList &args);
    void setId(const QString &id) { m_id = id; }
    void setDisplayName(const QString &name);
    void setIntervalMs(int ms);

    void start();
    void stop();
    void refreshNow();

signals:
    void rowsChanged();
    void statusChanged();

private:
    void poll();
    void onFinished(int code, QProcess::ExitStatus status);
    void setStatus(Status s);

    QString m_id;
    QString m_displayName;
    bool m_isLocal = true;
    QString m_sshAlias;
    QString m_program;
    QStringList m_args;
    QTimer m_timer;
    QProcess m_process;
    QVariantList m_rows;
    Status m_status = Pending;
    QString m_lastError;
    qint64 m_lastUpdatedMs = 0;
};
