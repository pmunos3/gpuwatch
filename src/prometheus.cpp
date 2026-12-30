#include "prometheus.h"

#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QTcpSocket>
#include <QTextStream>
#include <QTimer>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>

#include "backend.h"

namespace {
// Escape a label value per the Prometheus exposition format: backslash,
// double-quote and newline all get prefixed with a backslash. Nothing
// else needs escaping.
QString escapeLabel(const QString &raw) {
    QString out;
    out.reserve(raw.size() + 4);
    for (QChar c : raw) {
        if (c == '\\')       out.append("\\\\");
        else if (c == '"')   out.append("\\\"");
        else if (c == '\n')  out.append("\\n");
        else                 out.append(c);
    }
    return out;
}

// Pull a numeric MiB value out of a row field. Rows store memory as
// "1234 MiB"-shaped strings; the parsed MiB forms sit alongside in
// `memoryTotalMiB`/`memoryUsedMiB`. Prefer the parsed form.
double mibField(const QVariantMap &row, const QString &parsedKey, const QString &strKey) {
    const double parsed = row.value(parsedKey).toDouble();
    if (parsed > 0.0)
        return parsed;
    const QString s = row.value(strKey).toString();
    if (s.isEmpty() || s.startsWith('['))
        return 0.0;  // "[N/A]" sentinel
    return s.split(' ').value(0).toDouble();
}
}  // namespace

PrometheusServer::PrometheusServer(Backend *backend, QObject *parent)
    : QObject(parent), m_backend(backend) {
    connect(&m_server, &QTcpServer::newConnection,
            this, &PrometheusServer::onNewConnection);
}

bool PrometheusServer::start(const QString &listen, quint16 port) {
    m_listen = listen;
    m_port = port;
    QHostAddress addr;
    if (!addr.setAddress(listen)) {
        // Named addresses (localhost, "any") are accepted here too; fall
        // back to loopback-only on anything we don't recognize so we never
        // accidentally open the metrics port to the world.
        if (listen.compare("any", Qt::CaseInsensitive) == 0)
            addr = QHostAddress::Any;
        else
            addr = QHostAddress::LocalHost;
    }
    if (!m_server.listen(addr, port)) {
        qWarning("gpuwatch: prometheus listen on %s:%u failed: %s",
                 qUtf8Printable(listen), port,
                 qUtf8Printable(m_server.errorString()));
        return false;
    }
    m_port = m_server.serverPort();  // may differ from `port` if 0 was passed
    return true;
}

void PrometheusServer::onNewConnection() {
    // Fully non-blocking accept path. Browser polling at 300 ms (with up
    // to 6 concurrent fetches per origin) used to stall this slot inside
    // waitForReadyRead(250), starving the GPU-poll timer and pushing the
    // process to ~90% CPU until systemd killed it. Each socket now
    // accumulates its request through the readyRead signal, with a short
    // watchdog to drop clients that never finish sending headers.
    while (auto *sock = m_server.nextPendingConnection()) {
        sock->setProperty("gpuwatchBuf", QByteArray());
        connect(sock, &QTcpSocket::disconnected,
                sock, &QObject::deleteLater);

        // Watchdog: a well-formed GET fits in one TCP segment, so 2 s is
        // plenty. Abort rather than disconnectFromHost so a stuck TLS
        // probe or truncated header doesn't linger in CLOSE_WAIT.
        QPointer<QTcpSocket> guard(sock);
        QTimer::singleShot(2000, sock, [guard]() {
            if (guard && guard->state() != QAbstractSocket::UnconnectedState)
                guard->abort();
        });

        connect(sock, &QTcpSocket::readyRead, this, [this, sock]() {
            // Guard against re-entry: once we've written the response and
            // called disconnectFromHost(), Qt can still deliver one more
            // readyRead for bytes already in the kernel buffer. Doing the
            // work twice on a half-closed socket crashed the process.
            if (sock->property("gpuwatchDone").toBool()) {
                sock->readAll();  // drain so Qt stops re-firing
                return;
            }
            QByteArray buf = sock->property("gpuwatchBuf").toByteArray();
            buf.append(sock->readAll());
            // Cap unterminated header growth so a chatty client can't
            // pin unbounded memory. 16 KiB is far above any real GET.
            if (buf.size() > 16384) {
                sock->abort();
                return;
            }
            const int end = buf.indexOf("\r\n\r\n");
            if (end < 0) {
                sock->setProperty("gpuwatchBuf", buf);
                return;
            }
            sock->setProperty("gpuwatchDone", true);
            processRequest(sock, buf.left(end));
        });
    }
}

void PrometheusServer::processRequest(QTcpSocket *sock,
                                      const QByteArray &headerBlock) {
    const QList<QByteArray> lines = headerBlock.split('\n');
    const QByteArray requestLine = lines.value(0);
    QByteArray authHeader;
    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        if (line.isEmpty()) continue;
        if (line.toLower().startsWith("authorization:"))
            authHeader = line.mid(14).trimmed();
    }

    const QList<QByteArray> parts = requestLine.simplified().split(' ');
    const QByteArray method = parts.value(0);
    const QByteArray path = parts.value(1);

    QByteArray body;
    QByteArray status = "200 OK";
    QByteArray contentType = "text/plain; version=0.0.4; charset=utf-8";
    QByteArray extraHeaders;

    const QByteArray expected = m_backend ? m_backend->prometheusToken().toUtf8() : QByteArray();
    const bool requireAuth = !expected.isEmpty();
    bool authenticated = true;
    if (requireAuth) {
        authenticated = false;
        if (authHeader.toLower().startsWith("bearer ")) {
            const QByteArray given = authHeader.mid(7).trimmed();
            authenticated = (given == expected);
        }
    }

    if (requireAuth && !authenticated) {
        status = "401 Unauthorized";
        body = "unauthorized\n";
        extraHeaders.append("WWW-Authenticate: Bearer realm=\"gpuwatch\"\r\n");
    } else if (method != "GET") {
        status = "405 Method Not Allowed";
        body = "method not allowed\n";
    } else if (path == "/metrics") {
        body = renderMetrics();
    } else if (path == "/") {
        body = renderIndexHtml();
        contentType = "text/html; charset=utf-8";
    } else if (path == "/data" || path == "/data.json") {
        body = renderDataJson();
        contentType = "application/json; charset=utf-8";
    } else if (path == "/healthz") {
        body = "gpuwatch prometheus exporter\n";
    } else {
        status = "404 Not Found";
        body = "not found\n";
    }

    QByteArray response;
    response.append("HTTP/1.1 ");
    response.append(status);
    response.append("\r\n");
    response.append("Content-Type: ").append(contentType).append("\r\n");
    response.append("Content-Length: ")
            .append(QByteArray::number(body.size())).append("\r\n");
    response.append(extraHeaders);
    response.append("Connection: close\r\n\r\n");
    response.append(body);

    sock->write(response);
    sock->disconnectFromHost();
}

QByteArray PrometheusServer::renderMetrics() const {
    // Named helpers keep the HELP/TYPE lines readable and avoid repetition
    // for every metric. All metrics share the same label set.
    struct Metric {
        const char *name;
        const char *help;
        const char *kind;  // "gauge" for all of these
        QString (*value)(const QVariantMap &row);
    };
    const Metric metrics[] = {
        {"gpuwatch_temperature_celsius",
         "GPU core temperature in degrees Celsius",
         "gauge",
         [](const QVariantMap &row) {
             const double t = row.value("tempCelsius").toDouble();
             return t > 0.0 ? QString::number(t, 'f', 2) : QString();
         }},
        {"gpuwatch_power_watts",
         "Instantaneous GPU power draw in watts",
         "gauge",
         [](const QVariantMap &row) {
             const QString p = row.value("power").toString();
             if (p.isEmpty() || p.startsWith('[')) return QString();
             return p.split(' ').value(0);
         }},
        {"gpuwatch_utilization_percent",
         "GPU core utilization, 0 to 100",
         "gauge",
         [](const QVariantMap &row) {
             return QString::number(row.value("utilGpuPct").toDouble(), 'f', 2);
         }},
        {"gpuwatch_memory_used_bytes",
         "VRAM in use, in bytes",
         "gauge",
         [](const QVariantMap &row) {
             const double mib = mibField(row, "memoryUsedMiB", "memoryUsed");
             if (mib <= 0.0) return QString();
             return QString::number(qint64(mib * 1024.0 * 1024.0));
         }},
        {"gpuwatch_memory_total_bytes",
         "VRAM capacity, in bytes",
         "gauge",
         [](const QVariantMap &row) {
             const double mib = mibField(row, "memoryTotalMiB", "memoryTotal");
             if (mib <= 0.0) return QString();
             return QString::number(qint64(mib * 1024.0 * 1024.0));
         }},
        {"gpuwatch_fan_percent",
         "Fan duty cycle, 0 to 100; absent if the card has no fan sensor",
         "gauge",
         [](const QVariantMap &row) {
             const QVariant v = row.value("fanPct");
             bool ok = false;
             const int fan = v.toInt(&ok);
             if (!ok || fan < 0) return QString();
             return QString::number(fan);
         }},
    };

    QByteArray body;
    body.reserve(4096);
    const QVariantList rows = m_backend->gpus();
    // Emit each metric block in turn: HELP + TYPE then one line per row.
    // Grouping like this lines up with scrapers' preferred shape.
    for (const Metric &m : metrics) {
        body.append("# HELP ").append(m.name).append(' ').append(m.help).append('\n');
        body.append("# TYPE ").append(m.name).append(' ').append(m.kind).append('\n');
        for (const QVariant &v : rows) {
            const QVariantMap row = v.toMap();
            const QString value = m.value(row);
            if (value.isEmpty())
                continue;  // skip N/A fields — Prometheus prefers absent to 0
            // Rows don't carry an explicit vendor label; the source's id
            // ends with the vendor slug (`local:nvidia`, `ssh:llm0:intel`).
            const QString hostId = row.value("hostId").toString();
            const QString vendor = hostId.section(':', -1);
            body.append(m.name);
            body.append("{host=\"").append(escapeLabel(row.value("host").toString()).toUtf8()).append("\"");
            body.append(",vendor=\"").append(escapeLabel(vendor).toUtf8()).append("\"");
            body.append(",index=\"").append(QByteArray::number(row.value("index").toInt())).append("\"");
            body.append(",name=\"").append(escapeLabel(row.value("name").toString()).toUtf8()).append("\"");
            body.append(",uuid=\"").append(escapeLabel(row.value("uuid").toString()).toUtf8()).append("\"");
            body.append("} ").append(value.toUtf8()).append('\n');
        }
    }
    return body;
}

#include "prometheus_dashboard.inl"
