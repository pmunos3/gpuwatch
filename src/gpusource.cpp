#include "gpusource.h"

#include <QDateTime>
#include <QDir>
#include <QHash>
#include <QStandardPaths>

#include "backend.h"  // parseCsv, parseComputeApps

namespace {
// Each source runs two streaming nvidia-smi processes in parallel inside one
// shell, with `sed` prefixing each stdout line so the parser can
// demultiplex them:
//   G|<csv-line>   → metrics row from `--query-gpu=... -lms 1000`
//   P|<csv-line>   → process row from a slow shell loop around compute-apps
//   P|===END===    → marks the end of one compute-apps iteration
// A trap kills the children when the outer process dies so ssh disconnect
// or a local kill doesn't leak nvidia-smi.
QString buildStreamCmd(const QStringList &queryArgs) {
    QString gpuFields;
    for (const QString &a : queryArgs) gpuFields += " " + a;
    return QString(
        "trap 'kill 0' EXIT INT TERM; "
        "stdbuf -oL nvidia-smi%1 -lms 1000 | sed -u 's/^/G|/' & "
        "while :; do "
        "nvidia-smi --query-compute-apps=gpu_uuid,pid,process_name,used_memory --format=csv "
        "| sed 's/^/P|/'; "
        "printf 'P|===END===\\n'; sleep 3; "
        "done").arg(gpuFields);
}
}  // namespace

GpuSource::~GpuSource() {
    m_stopping = true;
    if (m_process.state() != QProcess::NotRunning) {
        m_process.terminate();
        if (!m_process.waitForFinished(500))
            m_process.kill();
        m_process.waitForFinished(500);
    }
}

GpuSource::GpuSource(QObject *parent) : QObject(parent) {
    m_watchdog.setInterval(10000);
    connect(&m_watchdog, &QTimer::timeout, this, &GpuSource::onWatchdog);

    m_restartTimer.setSingleShot(true);
    connect(&m_restartTimer, &QTimer::timeout, this, &GpuSource::startProcess);

    connect(&m_process, &QProcess::readyReadStandardOutput, this, &GpuSource::onReadyRead);
    connect(&m_process, &QProcess::finished, this, &GpuSource::onFinished);
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (m_process.state() == QProcess::NotRunning)
            onFinished(-1, QProcess::CrashExit);
    });
}

void GpuSource::configureLocal(const QStringList &queryArgs) {
    m_isLocal = true;
    m_sshAlias.clear();
    m_program = "sh";
    m_args = {"-c", buildStreamCmd(queryArgs)};
    if (m_id.isEmpty()) m_id = "local";
    if (m_displayName.isEmpty()) m_displayName = tr("local");
}

void GpuSource::configureSsh(const QString &alias, const QStringList &queryArgs) {
    m_isLocal = false;
    m_sshAlias = alias;
    QString ctlDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (ctlDir.isEmpty()) ctlDir = QDir::tempPath();
    QDir().mkpath(ctlDir + "/gpuwatch-ssh");
    const QString ctlPath = ctlDir + "/gpuwatch-ssh/%r@%h:%p";
    m_program = "ssh";
    m_args = {"-o", "BatchMode=yes", "-o", "ConnectTimeout=5",
              "-o", "StrictHostKeyChecking=accept-new",
              "-o", "ControlMaster=auto",
              "-o", "ControlPersist=60s",
              "-o", "ControlPath=" + ctlPath,
              "-o", "ServerAliveInterval=5",
              "-o", "ServerAliveCountMax=2",
              alias, buildStreamCmd(queryArgs)};
    if (m_id.isEmpty()) m_id = "ssh:" + alias;
    if (m_displayName.isEmpty()) m_displayName = alias;
}

void GpuSource::setCommand(const QString &program, const QStringList &args) {
    m_program = program;
    m_args = args;
}

void GpuSource::setDisplayName(const QString &name) {
    if (name == m_displayName) return;
    m_displayName = name;
    emit statusChanged();
}

void GpuSource::setIntervalMs(int ms) {
    // Pacing lives in nvidia-smi's own `-lms`; the interval is fixed at 1s.
    Q_UNUSED(ms);
}

void GpuSource::start() {
    m_stopping = false;
    startProcess();
}

void GpuSource::stop() {
    m_stopping = true;
    m_restartTimer.stop();
    m_watchdog.stop();
    if (m_process.state() != QProcess::NotRunning) {
        m_process.terminate();
        if (!m_process.waitForFinished(500))
            m_process.kill();
    }
}

void GpuSource::refreshNow() {
    if (m_stopping) return;
    if (m_process.state() != QProcess::NotRunning) return;
    m_restartTimer.stop();
    startProcess();
}

void GpuSource::startProcess() {
    if (m_stopping) return;
    if (m_program.isEmpty()) return;
    if (m_process.state() != QProcess::NotRunning) return;
    m_buffer.clear();
    m_rawAccum.clear();
    m_gpuHeader.clear();
    m_gpuRowBuffer.clear();
    m_procHeader.clear();
    m_procRowBuffer.clear();
    setStatus(Polling);
    m_watchdog.start();
    m_process.start(m_program, m_args);
}

void GpuSource::onReadyRead() {
    const QByteArray chunk = m_process.readAllStandardOutput();
    m_buffer.append(chunk);
    m_rawAccum.append(chunk);
    for (;;) {
        const int nl = m_buffer.indexOf('\n');
        if (nl < 0) break;
        const QByteArray line = m_buffer.left(nl);
        m_buffer.remove(0, nl + 1);
        processLine(line);
    }
}

void GpuSource::processLine(const QByteArray &rawLine) {
    const QString line = QString::fromUtf8(rawLine).trimmed();
    if (line.isEmpty()) return;

    const bool isGpu = line.startsWith("G|");
    const bool isProc = line.startsWith("P|");
    if (!isGpu && !isProc) return;  // unknown line, drop silently
    const QString body = line.mid(2);

    if (isGpu) {
        if (body.startsWith("index")) {
            m_gpuHeader = body;
            return;
        }
        // An index==0 row marks the start of a new iteration if we already
        // buffered rows for the previous one. Flush, then accumulate.
        const int comma = body.indexOf(',');
        const QString idxField = comma > 0 ? body.left(comma).trimmed() : QString();
        if (idxField == "0" && !m_gpuRowBuffer.isEmpty())
            flushGpuIteration();
        m_gpuRowBuffer.append(body);
        return;
    }

    // Processes stream.
    if (body == "===END===") {
        flushProcIteration();
        return;
    }
    if (body.startsWith("gpu_uuid")) {
        m_procHeader = body;
        return;
    }
    m_procRowBuffer.append(body);
}

void GpuSource::flushGpuIteration() {
    if (m_gpuHeader.isEmpty() || m_gpuRowBuffer.isEmpty()) {
        m_gpuRowBuffer.clear();
        return;
    }
    QString csv = m_gpuHeader + "\n";
    csv += m_gpuRowBuffer.join('\n');
    csv += '\n';
    m_gpuRowBuffer.clear();

    QString parseError;
    QVariantList rows = Backend::parseCsv(csv, &parseError);
    if (!parseError.isEmpty()) {
        m_lastError = parseError;
        emit statusChanged();
        return;
    }
    emitWithProcs(std::move(rows));
}

void GpuSource::flushProcIteration() {
    if (m_procHeader.isEmpty()) {
        m_procRowBuffer.clear();
        m_lastProcs.clear();
        return;
    }
    QString csv = m_procHeader + "\n";
    if (!m_procRowBuffer.isEmpty())
        csv += m_procRowBuffer.join('\n') + '\n';
    m_procRowBuffer.clear();
    m_lastProcs = Backend::parseComputeApps(csv);
}

void GpuSource::emitWithProcs(QVariantList rows) {
    QHash<QString, QVariantList> procsByUuid;
    for (const QVariant &p : std::as_const(m_lastProcs)) {
        const QString uuid = p.toMap().value("uuid").toString();
        procsByUuid[uuid].append(p);
    }
    for (int i = 0; i < rows.size(); ++i) {
        QVariantMap row = rows[i].toMap();
        row["host"] = m_displayName;
        row["hostId"] = m_id;
        row["processes"] = procsByUuid.value(row.value("uuid").toString());
        rows[i] = row;
    }
    m_rows = rows;
    m_lastError.clear();
    m_lastUpdatedMs = QDateTime::currentMSecsSinceEpoch();
    m_consecutiveFailures = 0;
    m_watchdog.start();
    setStatus(Ok);
    emit rowsChanged();
}

void GpuSource::processBatch(const QString &gpuPart, const QString &procPart) {
    // One-shot fallback for the test fakes: they echo a CSV once and exit
    // without any streaming markers. Treat the whole chunk as one iteration.
    QString parseError;
    QVariantList rows = Backend::parseCsv(gpuPart, &parseError);
    if (!parseError.isEmpty()) {
        m_lastError = parseError;
        emit statusChanged();
        return;
    }
    m_lastProcs = Backend::parseComputeApps(procPart);
    emitWithProcs(std::move(rows));
}

void GpuSource::onFinished(int code, QProcess::ExitStatus status) {
    m_watchdog.stop();
    const QByteArray tail = m_process.readAllStandardOutput();
    m_buffer.append(tail);
    m_rawAccum.append(tail);
    // Drain complete tagged lines in case the stream died mid-iteration.
    while (true) {
        const int nl = m_buffer.indexOf('\n');
        if (nl < 0) break;
        processLine(m_buffer.left(nl));
        m_buffer.remove(0, nl + 1);
    }
    if (!m_gpuRowBuffer.isEmpty())
        flushGpuIteration();

    const QString err = QString::fromUtf8(m_process.readAllStandardError()).trimmed();
    const bool normal = (status == QProcess::NormalExit && code == 0);

    // One-shot fallback for the test fakes: they echo a CSV once and exit
    // with no G|/P| prefix. If this process never emitted a tagged line,
    // treat the entire captured stdout as a single untagged batch.
    if (normal && m_gpuHeader.isEmpty() && m_procHeader.isEmpty() && !m_rawAccum.isEmpty()) {
        processBatch(QString::fromUtf8(m_rawAccum), QString());
    }
    m_buffer.clear();
    m_rawAccum.clear();

    if (!normal && !m_stopping) {
        m_lastError = err.isEmpty() ? tr("exit %1").arg(code) : err;
        setStatus(Offline);
        ++m_consecutiveFailures;
    }
    if (m_stopping) return;

    int delay = 2000;
    for (int i = 1; i < m_consecutiveFailures && delay < 30000; ++i) delay *= 2;
    if (delay > 30000) delay = 30000;
    m_restartTimer.start(delay);
}

void GpuSource::onWatchdog() {
    if (m_stopping) return;
    if (m_process.state() == QProcess::NotRunning) return;
    m_lastError = tr("no data for %1 ms").arg(m_watchdog.interval());
    m_process.terminate();
    if (!m_process.waitForFinished(500))
        m_process.kill();
    setStatus(Offline);
}

void GpuSource::setStatus(Status s) {
    if (s == m_status) return;
    m_status = s;
    emit statusChanged();
}
