#pragma once

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QProcess>
#include <QStringList>
#include <QTimer>
#include <QVariantList>

// One pollable source of GPU rows from one vendor's tool, running locally
// or `ssh <alias> ...` on another host. Backend owns a list of these and
// merges their rows; each keeps its own subprocess, buffer, and
// reachability state so a flaky vendor path or remote can't stall the
// whole view.
class GpuSource : public QObject {
    Q_OBJECT
public:
    enum Status { Pending, Polling, Ok, Offline };
    Q_ENUM(Status)

    // Vendor the source talks to. Different vendors mean different
    // streaming commands, different parsers, and (for Intel in particular)
    // different privilege requirements.
    enum Vendor {
        VendorNvidia,  // nvidia-smi: streams CSV via `-lms 1000`
        VendorIntel,   // intel_gpu_top -J: streams JSON frames (needs CAP_PERFMON)
        VendorAmd,     // rocm-smi -j in a shell loop (wired in v0.13.1)
    };
    Q_ENUM(Vendor)

    explicit GpuSource(QObject *parent = nullptr);
    ~GpuSource() override;

    QString id() const { return m_id; }
    QString displayName() const { return m_displayName; }
    bool isLocal() const { return m_isLocal; }
    QString sshAlias() const { return m_sshAlias; }
    Vendor vendor() const { return m_vendor; }
    QVariantList rows() const { return m_rows; }
    Status status() const { return m_status; }
    QString lastError() const { return m_lastError; }
    qint64 lastUpdatedMs() const { return m_lastUpdatedMs; }

    // Local vendor source. For NVIDIA, bundles the GPU query and the
    // compute-apps query into one `sh -c` so processes land in the same
    // poll as metrics. For Intel, runs `intel_gpu_top -J` under `sudo -n`
    // because perf counters need CAP_PERFMON; users who don't want sudo
    // can `setcap cap_perfmon,cap_sys_admin+ep /usr/bin/intel_gpu_top`.
    void configureLocal(Vendor vendor, const QStringList &queryArgs = {});
    // SSH to another host and run the vendor's command remotely.
    void configureSsh(Vendor vendor, const QString &alias, const QStringList &queryArgs = {});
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
    // NVIDIA streaming: demultiplexes G|/P| tagged lines.
    void processLine(const QByteArray &line);
    void flushGpuIteration();
    void flushProcIteration();
    // Intel streaming: intel_gpu_top -J emits a JSON array of frames; we
    // split at object boundaries and parse each full frame.
    // Handles both intel_gpu_top -J (continuous JSON array of frames) and
    // the rocm-smi -j shell loop (one complete JSON object per sample),
    // dispatching to the right parser based on m_vendor.
    void processJsonFrames(const QByteArray &chunk);

    // AMD-only: maps card index to the UUID stamped on that card by the
    // most recent metrics frame, so a later process-list frame knows which
    // UUID to tag each proc with.
    QHash<int, QString> m_amdIndexToUuid;
    void processBatch(const QString &gpuPart, const QString &procPart);  // one-shot fallback
    void emitWithProcs(QVariantList rows);
    void onFinished(int code, QProcess::ExitStatus status);
    void onWatchdog();
    void setStatus(Status s);
    static QString vendorStreamCmd(Vendor v, const QStringList &queryArgs);

    QString m_id;
    QString m_displayName;
    Vendor m_vendor = VendorNvidia;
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
    // Intel JSON brace-counting state: intel_gpu_top -J emits a growing
    // JSON array `[\n{...},\n{...},\n…`. We count brace nesting so a
    // nested object inside a frame doesn't false-trigger a flush.
    int m_jsonDepth = 0;
    QByteArray m_jsonFrame;
    QVariantList m_rows;
    Status m_status = Pending;
    QString m_lastError;
    qint64 m_lastUpdatedMs = 0;
    int m_consecutiveFailures = 0;
    bool m_stopping = false;
    // Windows-native NVIDIA mode: nvidia-smi.exe is invoked directly (no
    // shell wrapper), so onReadyRead has to prepend "G|" to every raw CSV
    // line before processLine() sees it. On Linux this stays false and the
    // shell wrapper does the tagging.
    bool m_prefixRawWithG = false;
};
