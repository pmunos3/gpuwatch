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

    // Local nvidia-smi — bundles the GPU query and the compute-apps query in
    // one `sh -c` so processes land in the same poll as metrics.
    void configureLocal(const QStringList &queryArgs);
    // `ssh ... nvidia-smi <query>; nvidia-smi --query-compute-apps=...`.
    void configureSsh(const QString &alias, const QStringList &queryArgs);
    // Direct override, used by the test suite.
    void setCommand(const QString &program, const QStringList &args);
    void setId(const QString &id) { m_id = id; }
    void setDisplayName(const QString &name);
    void setIntervalMs(int ms);

    void start();
    void stop();
    void refreshNow();  // no-op in streaming mode, kept so the UI can call it

signals:
    void rowsChanged();
    void statusChanged();

private:
    void startProcess();
    void onReadyRead();
    void processLine(const QByteArray &line);
    void flushGpuIteration();
    void flushProcIteration();
    void processBatch(const QString &gpuPart, const QString &procPart);  // one-shot fallback
    void emitWithProcs(QVariantList rows);
    void onFinished(int code, QProcess::ExitStatus status);
    void onWatchdog();
    void setStatus(Status s);

    QString m_id;
    QString m_displayName;
    bool m_isLocal = true;
    QString m_sshAlias;
    QString m_program;
    QStringList m_args;
    QTimer m_watchdog;     // restart if no data arrives within the window
    QTimer m_restartTimer;  // backoff delay between restarts
    QProcess m_process;
    QByteArray m_buffer;   // raw stdout waiting for a newline split
    QByteArray m_rawAccum;  // kept for the one-shot untagged fallback
    // Streamed-mode accumulators. The source feeds two tagged streams
    // (G| for metrics, P| for processes); we buffer rows between iteration
    // boundaries detected by the `index` field resetting to 0 (GPUs) or by
    // the `===END===` sentinel the shell loop prints (processes).
    QString m_gpuHeader;
    QStringList m_gpuRowBuffer;
    QString m_procHeader;
    QStringList m_procRowBuffer;
    QVariantList m_lastProcs;
    QVariantList m_rows;
    Status m_status = Pending;
    QString m_lastError;
    qint64 m_lastUpdatedMs = 0;
    int m_consecutiveFailures = 0;
    bool m_stopping = false;
};
