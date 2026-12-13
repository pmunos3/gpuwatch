#include "gpusource.h"

#include "backend.h"  // parseCsv

GpuSource::~GpuSource() {
    if (m_process.state() != QProcess::NotRunning) {
        m_process.terminate();
        if (!m_process.waitForFinished(500))
            m_process.kill();
        m_process.waitForFinished(500);
    }
}

GpuSource::GpuSource(QObject *parent) : QObject(parent) {
    m_timer.setInterval(1000);
    connect(&m_timer, &QTimer::timeout, this, &GpuSource::poll);
    connect(&m_process, &QProcess::finished, this, &GpuSource::onFinished);
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (m_process.state() == QProcess::NotRunning)
            onFinished(-1, QProcess::CrashExit);
    });
}

void GpuSource::configureLocal(const QStringList &queryArgs) {
    m_isLocal = true;
    m_sshAlias.clear();
    m_program = "nvidia-smi";
    m_args = queryArgs;
    if (m_id.isEmpty())
        m_id = "local";
    if (m_displayName.isEmpty())
        m_displayName = tr("local");
}

void GpuSource::configureSsh(const QString &alias, const QStringList &queryArgs) {
    m_isLocal = false;
    m_sshAlias = alias;
    m_program = "ssh";
    // BatchMode=yes: fail instead of prompting for a password.
    // ConnectTimeout=5: don't hang forever on an unreachable host.
    // StrictHostKeyChecking=accept-new: accept an unseen host key on first
    // contact (writing it to known_hosts) but still reject a changed one, so
    // adding a brand-new hostname or IP in the hosts dialog just works
    // without a separate manual ssh to pin the key.
    m_args = {"-o", "BatchMode=yes", "-o", "ConnectTimeout=5",
              "-o", "StrictHostKeyChecking=accept-new", alias, "nvidia-smi"};
    m_args.append(queryArgs);
    if (m_id.isEmpty())
        m_id = "ssh:" + alias;
    if (m_displayName.isEmpty())
        m_displayName = alias;
}

void GpuSource::setCommand(const QString &program, const QStringList &args) {
    m_program = program;
    m_args = args;
}

void GpuSource::setDisplayName(const QString &name) {
    if (name == m_displayName)
        return;
    m_displayName = name;
    // The merged row shows displayName as the "host" field, so a rename
    // bubbles up on the next poll; emit statusChanged so the section header
    // re-evaluates in QML even without new rows.
    emit statusChanged();
}

void GpuSource::setIntervalMs(int ms) {
    m_timer.setInterval(ms);
}

void GpuSource::start() {
    m_timer.start();
    poll();
}

void GpuSource::stop() {
    m_timer.stop();
}

void GpuSource::refreshNow() {
    poll();
}

void GpuSource::poll() {
    if (m_process.state() != QProcess::NotRunning)
        return;
    setStatus(Polling);
    m_process.start(m_program, m_args);
}

void GpuSource::onFinished(int code, QProcess::ExitStatus status) {
    const QString out = QString::fromUtf8(m_process.readAllStandardOutput());
    const QString err = QString::fromUtf8(m_process.readAllStandardError()).trimmed();
    if (status != QProcess::NormalExit || code != 0) {
        m_lastError = err.isEmpty() ? tr("exit %1").arg(code) : err;
        // Keep the last-known rows so the card doesn't blink; the section
        // header shows the offline badge instead.
        setStatus(Offline);
        return;
    }
    QString parseError;
    QVariantList rows = Backend::parseCsv(out, &parseError);
    if (!parseError.isEmpty()) {
        m_lastError = parseError;
        setStatus(Offline);
        return;
    }
    // Tag each row with this source so Backend can group them and the QML
    // section delegate knows which host to show.
    for (int i = 0; i < rows.size(); ++i) {
        QVariantMap row = rows[i].toMap();
        row["host"] = m_displayName;
        row["hostId"] = m_id;
        rows[i] = row;
    }
    m_rows = rows;
    m_lastError.clear();
    m_lastUpdatedMs = QDateTime::currentMSecsSinceEpoch();
    setStatus(Ok);
    emit rowsChanged();
}

void GpuSource::setStatus(Status s) {
    if (s == m_status)
        return;
    m_status = s;
    emit statusChanged();
}
