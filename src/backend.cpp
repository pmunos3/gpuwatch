#include "backend.h"

#include <QDateTime>
#include <QLocale>
#include <QRegularExpression>

Backend::~Backend() {
    // Qt warns "QProcess: Destroyed while process is still running" otherwise.
    // Terminate politely, then force-kill if the process ignores it, so the
    // app (and the tests, under QT_QPA_PLATFORM=offscreen) exit cleanly.
    if (m_process.state() != QProcess::NotRunning) {
        m_process.terminate();
        if (!m_process.waitForFinished(500))
            m_process.kill();
        m_process.waitForFinished(500);
    }
}

Backend::Backend(QObject *parent) : QObject(parent) {
    m_program = "nvidia-smi";
    m_args = QStringList{
        "--query-gpu=index,name,temperature.gpu,power.draw,memory.total,memory.reserved,memory.free,memory.used,utilization.memory,utilization.gpu,uuid,serial,fan.speed,pci.bus_id",
        "--format=csv",
    };
    m_timer.setInterval(1000);
    connect(&m_timer, &QTimer::timeout, this, &Backend::poll);
    connect(&m_process, &QProcess::finished, this, &Backend::onFinished);
    // QProcess also reports a failure to start through errorOccurred; funnel
    // both through onFinished so the error path is one piece of code.
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (m_process.state() == QProcess::NotRunning)
            onFinished(-1, QProcess::CrashExit);
    });
}

void Backend::setCommand(const QString &program, const QStringList &args) {
    m_program = program;
    m_args = args;
}

void Backend::setPaused(bool paused) {
    if (paused == m_paused)
        return;
    m_paused = paused;
    if (paused) {
        m_timer.stop();
    } else {
        m_timer.start();
        poll();
    }
    emit pausedChanged();
}

void Backend::start() {
    m_timer.start();
    poll();
}

void Backend::primaryAction() { setPaused(!m_paused); }

void Backend::refreshNow() { poll(); }

void Backend::poll() {
    if (m_process.state() != QProcess::NotRunning)
        return;
    m_process.start(m_program, m_args);
}

void Backend::onFinished(int code, QProcess::ExitStatus status) {
    const QString out = QString::fromUtf8(m_process.readAllStandardOutput());
    const QString err = QString::fromUtf8(m_process.readAllStandardError()).trimmed();
    if (status != QProcess::NormalExit || code != 0) {
        m_error = err.isEmpty() ? tr("nvidia-smi failed (exit %1)").arg(code) : err;
        emit errorChanged();
        return;
    }
    QString parseError;
    const QVariantList rows = parseCsv(out, &parseError);
    if (!parseError.isEmpty()) {
        m_error = parseError;
        emit errorChanged();
        return;
    }
    m_gpus = rows;
    emit gpusChanged();
    if (!m_error.isEmpty()) {
        m_error.clear();
        emit errorChanged();
    }
    m_lastUpdated = QLocale().toString(QDateTime::currentDateTime().time(), QLocale::LongFormat);
    emit lastUpdatedChanged();
}

QVariantList Backend::parseCsv(const QString &csv, QString *error) {
    QVariantList rows;
    const QStringList lines = csv.split('\n', Qt::SkipEmptyParts);
    if (lines.size() < 2) {
        if (error)
            *error = tr("nvidia-smi returned no GPU rows");
        return rows;
    }
    const auto num = [](const QString &field) {
        static const QRegularExpression nonNumeric("[^0-9.]+");
        QString t = field;
        t.remove(nonNumeric);
        bool ok = false;
        const double v = t.toDouble(&ok);
        return ok ? v : 0.0;
    };
    for (int i = 1; i < lines.size(); ++i) {
        const QStringList fields = lines[i].split(',');
        if (fields.size() < 10)
            continue;
        QVariantMap row;
        const auto f = [&](int k) { return fields[k].trimmed(); };
        row["index"] = f(0);
        row["name"] = f(1);
        row["temperature"] = f(2);
        row["power"] = f(3);
        row["memoryTotal"] = f(4);
        row["memoryReserved"] = f(5);
        row["memoryFree"] = f(6);
        row["memoryUsed"] = f(7);
        row["utilMemory"] = f(8);
        row["utilGpu"] = f(9);
        // uuid and serial were added later; older nvidia-smi builds that
        // return fewer columns still show the rest without failing here.
        row["uuid"] = fields.size() > 10 ? f(10) : QString();
        row["serial"] = fields.size() > 11 ? f(11) : QString();
        row["fan"] = fields.size() > 12 ? f(12) : QString();
        row["pci"] = fields.size() > 13 ? f(13) : QString();
        row["memoryUsedMiB"] = num(f(7));
        row["memoryTotalMiB"] = num(f(4));
        row["utilGpuPct"] = num(f(9));
        // Fan percent as a number, or -1 when the card doesn't report it,
        // so the icon can spin at the real fan speed when it is known.
        row["fanPct"] = (fields.size() > 12 && f(12) != "[N/A]") ? num(f(12)) : -1.0;
        rows.append(row);
    }
    return rows;
}
