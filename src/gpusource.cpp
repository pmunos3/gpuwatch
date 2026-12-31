#include "gpusource.h"

#include <QDateTime>
#include <QDir>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QStandardPaths>
#ifndef Q_OS_WIN
#include <unistd.h>
#endif

#include "backend.h"  // parseCsv, parseComputeApps

namespace {
// NVIDIA: run two streaming nvidia-smi processes in parallel inside one shell
// with `sed` prefixing each stdout line so the parser can demultiplex them:
//   G|<csv-line>   → metrics row from `--query-gpu=... -lms 1000`
//   P|<csv-line>   → process row from a slow shell loop around compute-apps
//   P|===END===    → marks the end of one compute-apps iteration
// A trap kills the children when the outer process dies so ssh disconnect
// or a local kill doesn't leak nvidia-smi.
QString buildNvidiaCmd(const QStringList &queryArgs) {
    QString gpuFields;
    for (const QString &a : queryArgs) gpuFields += " " + a;
    return QString(
        "trap 'trap - EXIT INT TERM; kill 0' EXIT INT TERM; "
        "stdbuf -oL nvidia-smi%1 -lms 1000 | sed -u 's/^/G|/' & "
        "while :; do "
        "nvidia-smi --query-compute-apps=gpu_uuid,pid,process_name,used_memory --format=csv "
        "| sed 's/^/P|/'; "
        "printf 'P|===END===\\n'; sleep 3; "
        "done").arg(gpuFields);
}

// Intel: intel_gpu_top -J streams JSON frames natively — no outer shell loop
// needed. It needs CAP_PERFMON to read i915 perf counters; try `sudo -n`
// first so passwordless-sudo setups just work, then fall back to running it
// directly (which assumes the user has `setcap cap_perfmon,cap_sys_admin+ep`
// on the binary, or they're root). The `|| exec` keeps the shell process
// alive with the second command's exit status.
QString buildIntelCmd() {
    return
        "trap 'trap - EXIT INT TERM; kill 0' EXIT INT TERM; "
        "if sudo -n true 2>/dev/null; then "
        "  exec stdbuf -oL sudo -n intel_gpu_top -J; "
        "else "
        "  exec stdbuf -oL intel_gpu_top -J; "
        "fi";
}

// AMD source: ship the shell emitter as a resource-embedded script so
// the same code path works for local and SSH sources without an extra
// install step on the remote. We wrap the script in a quoted heredoc
// (`bash <<'TOKEN'`) — single-quoted so bash does zero expansion on it,
// and TOKEN is picked to not appear anywhere in the body. For a local
// source, `sh -c` runs the heredoc directly; for an SSH source, ssh
// sends the whole heredoc as one argv string and the remote `sh`
// evaluates it the same way. The script picks its own track at
// startup — rocm-smi if any card* is reported, sysfs/hwmon otherwise.
QString buildAmdCmd() {
    QFile res(QStringLiteral(":/scripts/amdgpu-sysfs.sh"));
    QString script;
    if (res.open(QIODevice::ReadOnly))
        script = QString::fromUtf8(res.readAll());
    // A caller can override the embedded script with GPUWATCH_AMDGPU_SCRIPT
    // (dev convenience and the fixture smoke-test). Over SSH the override
    // reads the script locally and ships its contents in the heredoc; the
    // remote host doesn't need a matching file.
    const QByteArray envPath = qgetenv("GPUWATCH_AMDGPU_SCRIPT");
    if (!envPath.isEmpty()) {
        QFile f(QString::fromLocal8Bit(envPath));
        if (f.open(QIODevice::ReadOnly)) script = QString::fromUtf8(f.readAll());
    }
    if (script.isEmpty()) {
        // Last-ditch — tell the user why we have no AMD metrics instead
        // of silently returning nothing.
        return "echo 'gpuwatch: amdgpu-sysfs.sh missing from resource bundle' >&2; exit 2";
    }
    // Pick a delimiter that can't appear in the script body. The token
    // includes an rfc4122-like unlikely marker so hand-edits of the
    // script don't collide. assert at runtime just in case.
    static const QString token = QStringLiteral("GPUWATCH_AMD_SYSFS_HEREDOC_8f0c3a1c");
    if (script.contains(token))
        return "echo 'gpuwatch: heredoc token collided with script body' >&2; exit 2";
    QString cmd;
    cmd += "trap 'trap - EXIT INT TERM; kill 0' EXIT INT TERM; ";
    cmd += "exec bash -s <<'" + token + "'\n";
    cmd += script;
    if (!cmd.endsWith('\n')) cmd += '\n';
    cmd += token + "\n";
    return cmd;
}
}  // namespace

QString GpuSource::vendorStreamCmd(Vendor v, const QStringList &queryArgs) {
    switch (v) {
        case VendorNvidia: return buildNvidiaCmd(queryArgs);
        case VendorIntel:  return buildIntelCmd();
        case VendorAmd:    return buildAmdCmd();
    }
    return {};
}

GpuSource::~GpuSource() {
    m_stopping = true;
    // waitForFinished pumps the event loop. Any pending readyRead would
    // otherwise re-enter processLine / processJsonFrames and emit
    // rowsChanged while the object is being destroyed — disconnect the
    // process signals first so the pump drains the pipe silently.
    m_process.disconnect(this);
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

void GpuSource::configureLocal(Vendor vendor, const QStringList &queryArgs) {
    m_isLocal = true;
    m_vendor = vendor;
    // v0.22.5 — AMD sysfs emits one line of metrics instantly then a
    // multi-second emit_pids pass that writes the whole pids frame as a
    // single terminating newline. On hosts with many open DRM fds that
    // pass can exceed the 10 s default watchdog, so the AMD worker was
    // being killed before it could publish a single pids frame — leaving
    // the dashboard's AMD cards perpetually with an empty process list.
    // 30 s is plenty of slack even on a busy desktop with tens of GPU
    // clients, and NVIDIA still runs on the fast default.
    if (vendor == VendorAmd)
        m_watchdog.setInterval(30000);
    m_sshAlias.clear();
    m_prefixRawWithG = false;
#ifdef Q_OS_WIN
    // Windows has no POSIX shell to pipe nvidia-smi through sed + sleep
    // loops the way the Linux path does. For v0.21+ Windows ships with
    // NVIDIA monitoring only (no PID attribution, no AMD, no Intel), so
    // configureLocal spawns nvidia-smi.exe directly with its native
    // streaming flag and prepends "G|" to each raw line in onReadyRead
    // to keep the parser uniform with the Linux shell path.
    if (vendor == VendorNvidia) {
        m_program = "nvidia-smi.exe";
        m_args = queryArgs;
        m_args << "-lms" << "1000";
        m_prefixRawWithG = true;
    } else {
        // AMD / Intel on Windows aren't wired yet — leave the source
        // inert so Backend sees Status::Pending without a broken
        // subprocess spamming errors.
        m_program.clear();
        m_args.clear();
    }
#else
    m_program = "sh";
    m_args = {"-c", vendorStreamCmd(vendor, queryArgs)};
#endif
    if (m_id.isEmpty())
        m_id = QString("local:%1").arg(
            vendor == VendorIntel ? "intel" : vendor == VendorAmd ? "amd" : "nvidia");
    if (m_displayName.isEmpty()) m_displayName = tr("local");
}

void GpuSource::configureSsh(Vendor vendor, const QString &alias, const QStringList &queryArgs) {
    m_isLocal = false;
    m_vendor = vendor;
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
              alias, vendorStreamCmd(vendor, queryArgs)};
    if (m_id.isEmpty())
        m_id = QString("ssh:%1:%2").arg(alias,
            vendor == VendorIntel ? "intel" : vendor == VendorAmd ? "amd" : "nvidia");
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
    // v0.22.5 — put the child in its own process group before exec. The
    // NVIDIA bash wrapper uses `trap '... kill 0' EXIT` to reap its
    // nvidia-smi subprocesses, but by default QProcess leaves the child
    // in the parent's pgid, so `kill 0` was sending SIGTERM to gpuwatch
    // itself when bash exited (for any reason). The dashboard was then
    // "connection refused" until systemd restarted the service. setsid
    // breaks the chain: the shell becomes its own session/pgid leader
    // and `kill 0` only reaches its own subtree.
#ifndef Q_OS_WIN
    m_process.setChildProcessModifier([] { ::setsid(); });
#endif
    m_process.start(m_program, m_args);
}

void GpuSource::onReadyRead() {
    const QByteArray chunk = m_process.readAllStandardOutput();
    m_buffer.append(chunk);
    // m_rawAccum is a one-shot fallback for the untagged case (no G|/P|
    // header ever arrived from nvidia-smi). Once either tagged header
    // is in hand, the fallback path is unreachable, so appending to the
    // accumulator just grows memory forever on a long-lived `-lms 1000`
    // subprocess (v0.19.3 service was climbing to 1.5 GB in minutes and
    // getting OOM-killed). Only keep bytes while we're still waiting
    // for the first header; cap at 1 MiB in the pathological case.
    if (m_gpuHeader.isEmpty() && m_procHeader.isEmpty()) {
        if (m_rawAccum.size() + chunk.size() <= 1 * 1024 * 1024)
            m_rawAccum.append(chunk);
    } else if (!m_rawAccum.isEmpty()) {
        m_rawAccum.clear();
        m_rawAccum.squeeze();
    }
    if (m_vendor == VendorIntel || m_vendor == VendorAmd) {
        // Both Intel (intel_gpu_top -J, continuous JSON array) and AMD
        // (rocm-smi -j in a shell loop, one JSON object per cycle)
        // parse the same way: accumulate bytes until brace depth returns
        // to zero, then hand the complete frame to the vendor's parser.
        processJsonFrames(chunk);
        return;
    }
    // NVIDIA: line-tagged G|/P| streams. On Windows, nvidia-smi.exe runs
    // bare without the shell wrapper that would normally prepend "G|", so
    // we re-tag each raw CSV line in-process. Compute-apps / PID
    // attribution is not wired on Windows for v0.21, so no P| lines flow.
    for (;;) {
        const int nl = m_buffer.indexOf('\n');
        if (nl < 0) break;
        QByteArray line = m_buffer.left(nl);
        m_buffer.remove(0, nl + 1);
        if (m_prefixRawWithG && !line.startsWith("G|") && !line.startsWith("P|"))
            line.prepend("G|");
        processLine(line);
    }
}

void GpuSource::processJsonFrames(const QByteArray &chunk) {
    // Walk the chunk byte-by-byte, tracking brace depth. When depth returns
    // to zero after being >0, we have a complete top-level frame object.
    // The Intel stream's outer `[` and separating `,` and the AMD loop's
    // blank-line separators are all fed through but don't affect nesting;
    // they only arrive at depth 0, where we skip them.
    for (int i = 0; i < chunk.size(); ++i) {
        const char c = chunk[i];
        if (m_jsonDepth == 0 && c != '{') continue;
        m_jsonFrame.append(c);
        if (c == '{') ++m_jsonDepth;
        else if (c == '}') {
            --m_jsonDepth;
            if (m_jsonDepth == 0) {
                const QByteArray frame = m_jsonFrame;
                m_jsonFrame.clear();
                if (m_vendor == VendorIntel) {
                    QVariantList rows = Backend::parseIntelGpuTop(frame);
                    if (rows.isEmpty()) continue;
                    for (int r = 0; r < rows.size(); ++r) {
                        QVariantMap row = rows[r].toMap();
                        if (row.value("uuid").toString().isEmpty())
                            row["uuid"] = QString("intel-igpu-%1-%2")
                                             .arg(m_id, row.value("index").toString());
                        rows[r] = row;
                    }
                    emitWithProcs(std::move(rows));
                } else {
                    // AMD frames come in four kinds now:
                    //   rocm-smi metrics (top-level `card*` keys)
                    //   rocm-smi --showpids (top-level numeric keys)
                    //   sysfs metrics  ({"gpuwatch_amdgpu_sysfs": …})
                    //   sysfs pids     ({"gpuwatch_amdgpu_sysfs_pids": …})
                    // Try the sysfs shapes first (distinctive root key is
                    // a cheap check), then fall through to the rocm-smi
                    // parsers for ROCm hosts. All four produce rows in
                    // the same schema so the rest of this function stays
                    // vendor-agnostic.
                    QVariantList metrics = Backend::parseAmdSysfs(frame);
                    if (metrics.isEmpty())
                        metrics = Backend::parseRocmSmi(frame);
                    if (!metrics.isEmpty()) {
                        for (int r = 0; r < metrics.size(); ++r) {
                            QVariantMap row = metrics[r].toMap();
                            if (row.value("uuid").toString().isEmpty())
                                row["uuid"] = QString("amd-%1-%2")
                                                 .arg(m_id, row.value("index").toString());
                            metrics[r] = row;
                        }
                        // Cache the index→uuid map so the next process
                        // frame can stamp uuids, and emit immediately.
                        m_amdIndexToUuid.clear();
                        for (const QVariant &v : std::as_const(metrics)) {
                            const QVariantMap r = v.toMap();
                            m_amdIndexToUuid.insert(r.value("index").toInt(),
                                                     r.value("uuid").toString());
                        }
                        emitWithProcs(std::move(metrics));
                        continue;
                    }
                    QVariantList procs = Backend::parseAmdSysfsPids(frame);
                    if (procs.isEmpty())
                        procs = Backend::parseRocmPids(frame);
                    if (procs.isEmpty()) continue;
                    // Stamp each proc's uuid from the card index. Falls
                    // back to the first known UUID when the dump didn't
                    // name a card (single-card hosts).
                    QString firstUuid;
                    for (auto it = m_amdIndexToUuid.constBegin();
                         it != m_amdIndexToUuid.constEnd(); ++it) {
                        if (firstUuid.isEmpty() || it.key() < 0) firstUuid = it.value();
                    }
                    for (int r = 0; r < procs.size(); ++r) {
                        QVariantMap p = procs[r].toMap();
                        const int idx = p.value("cardIndex").toInt();
                        p["uuid"] = m_amdIndexToUuid.value(idx, firstUuid);
                        procs[r] = p;
                    }
                    m_lastProcs = procs;
                    // Re-emit the current metrics rows with the fresh
                    // process list attached. No new metrics arrived this
                    // frame, so we reuse m_rows and refresh.
                    QVariantList refreshed;
                    for (const QVariant &v : std::as_const(m_rows))
                        refreshed.append(v);
                    if (!refreshed.isEmpty())
                        emitWithProcs(std::move(refreshed));
                }
            }
        }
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
