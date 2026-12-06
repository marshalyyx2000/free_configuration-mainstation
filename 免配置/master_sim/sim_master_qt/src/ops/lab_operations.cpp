#include "ops/lab_operations.h"
#include "ops/config_generator.h"
#include "ops/iec104_maintain_client.h"
#include "ops/lab_constants.h"
#include "mms/comm_state_support.h"
#include "mms/mms_client_bridge.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QHostAddress>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QProcess>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>

#include <chrono>
#include <exception>
#include <optional>
#include <stdexcept>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace LabOps {

namespace {

void noopLog(const QString&) {}

int countIedListDevices(const QByteArray& iedXml)
{
    const QString text = QString::fromUtf8(iedXml);
    int n = 0;
    int pos = 0;
    const QString tag = QStringLiteral("<Device");
    while ((pos = text.indexOf(tag, pos)) >= 0) {
        ++n;
        pos += tag.size();
    }
    return n;
}

void logIedListSubnets(const QByteArray& iedXml, const LabLogFn& log)
{
    const QString text = QString::fromUtf8(iedXml);
    const int n172 = text.count(QStringLiteral("172.16."));
    const int n10 = text.count(QStringLiteral("10.100.100."));
    log(QStringLiteral("本地下装台账: %1 台装置；ch_para 含 172.16.x=%2、10.100.100.x=%3")
            .arg(countIedListDevices(iedXml))
            .arg(n172)
            .arg(n10));
    if (n10 >= 5 && n172 == 0) {
        log(QStringLiteral(
            "警告: 台账仍是 10.100.100 仿真网段。江西站请用最新 SCD 生成配置，勿误用 master_sim/out 旧 26579 台账。"));
    }
}

QString resolveMmsCliPath()
{
    QString cliPath = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("mms_master_cli.exe"));
    if (!QFileInfo::exists(cliPath))
        cliPath = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("../bin/mms_master_cli.exe"));
    return cliPath;
}

std::optional<int> readCommStateEntryCount(const QString& host, int mmsPort, const LabLogFn& log)
{
    const QString cliPath = resolveMmsCliPath();
    if (!QFileInfo::exists(cliPath))
        return std::nullopt;

    QProcess proc;
    proc.setProgram(cliPath);
    proc.setWorkingDirectory(QFileInfo(cliPath).absolutePath());
    proc.setProcessChannelMode(QProcess::SeparateChannels);
#ifdef Q_OS_WIN
    proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
        args->flags |= CREATE_NO_WINDOW;
        args->startupInfo->dwFlags |= STARTF_USESHOWWINDOW;
        args->startupInfo->wShowWindow = SW_HIDE;
    });
#endif
    proc.start();
    if (!proc.waitForStarted(5000))
        return std::nullopt;

    proc.write(QJsonDocument(QJsonObject{
                               { QStringLiteral("cmd"), QStringLiteral("connect") },
                               { QStringLiteral("host"), host },
                               { QStringLiteral("port"), mmsPort },
                               { QStringLiteral("timeoutMs"), 120000 },
                           })
                   .toJson(QJsonDocument::Compact)
            + '\n');

    bool connected = false;
    const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + 30000;
    while (QDateTime::currentMSecsSinceEpoch() < deadline && !connected) {
        if (!proc.waitForReadyRead(500))
            continue;
        const QList<QByteArray> lines = proc.readAllStandardOutput().split('\n');
        for (QByteArray line : lines) {
            line = line.trimmed();
            if (line.isEmpty())
                continue;
            QJsonParseError err;
            const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
            if (err.error != QJsonParseError::NoError || !doc.isObject())
                continue;
            if (doc.object().value(QStringLiteral("evt")).toString() == QStringLiteral("connected"))
                connected = true;
        }
    }
    if (!connected) {
        proc.kill();
        return std::nullopt;
    }

    QThread::msleep(CommStateSupport::kPostConnectDelayMs);
    const QJsonObject commCmd =
        CommStateSupport::buildReadCommStateCommand(CommStateSupport::kDeployReadTimeoutMs, false, true);
    proc.write(QJsonDocument(commCmd).toJson(QJsonDocument::Compact) + '\n');

    std::optional<int> count;
    QString source;
    QString ref;
    const qint64 readDeadline = QDateTime::currentMSecsSinceEpoch() + 180000;
    while (QDateTime::currentMSecsSinceEpoch() < readDeadline && !count.has_value()) {
        if (!proc.waitForReadyRead(500))
            continue;
        const QList<QByteArray> lines = proc.readAllStandardOutput().split('\n');
        for (QByteArray line : lines) {
            line = line.trimmed();
            if (line.isEmpty())
                continue;
            QJsonParseError err;
            const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
            if (err.error != QJsonParseError::NoError || !doc.isObject())
                continue;
            const QJsonObject obj = doc.object();
            if (obj.value(QStringLiteral("evt")).toString() != QStringLiteral("comm_state"))
                continue;
            count = obj.value(QStringLiteral("entries")).toArray().size();
            source = obj.value(QStringLiteral("source")).toString();
            ref = obj.value(QStringLiteral("ref")).toString();
        }
    }

    proc.write(QJsonDocument(QJsonObject{ { QStringLiteral("cmd"), QStringLiteral("quit") } })
                   .toJson(QJsonDocument::Compact)
            + '\n');
    proc.waitForFinished(3000);
    if (proc.state() != QProcess::NotRunning)
        proc.kill();

    if (count.has_value()) {
        log(QStringLiteral("装置 dsCommState 条目: %1，ref=%2，source=%3")
                .arg(*count)
                .arg(ref.isEmpty() ? QString::fromUtf8(CommStateSupport::kDsCommStateRef) : ref)
                .arg(source.isEmpty() ? QStringLiteral("?") : source));
        if (source == QStringLiteral("smcd_fcda"))
            log(QStringLiteral("工况走 SMCD FCDA 后备路径，建议核对全量读集"));
    }
    return count;
}

class StepTimer {
public:
    explicit StepTimer(const LabLogFn& log)
        : m_log(log ? log : noopLog)
    {
        m_t0.start();
    }

    template <typename Fn>
    auto run(const QString& name, Fn fn) -> decltype(fn())
    {
        m_log(QStringLiteral("▶ %1 …").arg(name));
        QElapsedTimer t;
        t.start();
        auto result = fn();
        const double dt = t.elapsed() / 1000.0;
        m_steps.append({ name, dt });
        m_log(QStringLiteral("✔ %1 完成，耗时 %2").arg(name, formatDuration(dt)));
        return result;
    }

    void add(const QString& name, double seconds)
    {
        m_steps.append({ name, seconds });
        m_log(QStringLiteral("✔ %1 完成，耗时 %2").arg(name, formatDuration(seconds)));
    }

    void summary(const QString& title)
    {
        const double total = m_t0.elapsed() / 1000.0;
        m_log(QStringLiteral("—— %1 ——").arg(title));
        for (const auto& s : m_steps)
            m_log(QStringLiteral("  · %1: %2").arg(s.first, formatDuration(s.second)));
        m_log(QStringLiteral("  · 合计: %1").arg(formatDuration(total)));
    }

private:
    LabLogFn m_log;
    QElapsedTimer m_t0;
    QVector<QPair<QString, double>> m_steps;
};

std::optional<double> waitForMmsPort(const QString& host, int port, const QString& outDir, const LabLogFn& log)
{
    const double timeoutSec = kWaitMmsPortTimeoutSec;
    const double pollSec = kWaitMmsPortPollSec;
    const QString model = formatMb(modelSizeBytes(outDir));
    const bool alreadyUp = tcpReachable(host, port, 2000);
    if (alreadyUp) {
        log(QStringLiteral(
            "注意: %1:%2 此刻已通，多半是旧 router 未退出；先等 102 关闭后再计 genconfig/装载（模型 %3）…")
                .arg(host)
                .arg(port)
                .arg(model));
        const qint64 dropDeadline = QDateTime::currentMSecsSinceEpoch() + 600000;
        while (QDateTime::currentMSecsSinceEpoch() < dropDeadline && tcpReachable(host, port, 1500))
            QThread::msleep(2000);
        if (tcpReachable(host, port, 1500)) {
            log(QStringLiteral(
                "102 一直未关闭：装置未结束旧 iec61850router，新台账未装载。"
                "主站已通过运维规约下发 SYS 补丁结束旧进程；若仍占用 102，请重新「下装并生效」。"));
            return std::nullopt;
        }
        log(QStringLiteral("102 已关闭，开始计时等待重新生成/装载…"));
    }

    QElapsedTimer t;
    t.start();
    const qint64 deadline = t.elapsed() + qint64(timeoutSec * 1000);
    int lastReport = -1;
    log(QStringLiteral("等待装置 genconfig/装载完成（模型 %1，预期 %2）…").arg(model, QString::fromUtf8(GENCONFIG_HINT_TEXT)));
    while (t.elapsed() < qint64(timeoutSec * 1000)) {
        const double elapsed = t.elapsed() / 1000.0;
        if (tcpReachable(host, port, 2000)) {
            log(QStringLiteral("MMS %1:%2 已监听，装置侧耗时 %3").arg(host).arg(port).arg(formatDuration(elapsed)));
            return elapsed;
        }
        const int bucket = int(elapsed / 15);
        if (bucket != lastReport) {
            lastReport = bucket;
            log(QStringLiteral("  …仍在生成/装载模型，已等待 %1").arg(formatDuration(elapsed)));
        }
        QThread::msleep(int(pollSec * 1000));
        Q_UNUSED(deadline);
    }
    log(QStringLiteral("超时：%1 秒内 %2:%3 仍未监听").arg(int(timeoutSec)).arg(host).arg(port));
    return std::nullopt;
}

} // namespace

bool tcpReachable(const QString& host, int port, int timeoutMs)
{
    const QString trimmed = host.trimmed();
    if (trimmed.isEmpty() || port <= 0 || port > 65535)
        return false;
    constexpr int kAttempts = 3;
    constexpr int kRetryGapMs = 400;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        QTcpSocket sock;
        sock.setProxy(QNetworkProxy::NoProxy);
        const QHostAddress addr(trimmed);
        if (addr.protocol() == QAbstractSocket::IPv4Protocol)
            sock.connectToHost(addr, static_cast<quint16>(port));
        else
            sock.connectToHost(trimmed, static_cast<quint16>(port), QIODevice::ReadWrite,
                               QAbstractSocket::IPv4Protocol);
        if (sock.waitForConnected(timeoutMs))
            return true;
        if (attempt + 1 < kAttempts)
            QThread::msleep(kRetryGapMs);
    }
    return false;
}

qint64 modelSizeBytes(const QString& outDir)
{
    const QStringList names = { QStringLiteral("station.SMCD"), QStringLiteral("station.zip") };
    for (const QString& name : names) {
        const QString path = QDir(outDir).absoluteFilePath(name);
        if (QFileInfo::exists(path))
            return QFileInfo(path).size();
    }
    return 0;
}

QString formatMb(qint64 numBytes)
{
    if (numBytes <= 0)
        return QStringLiteral("—");
    return QStringLiteral("%1 MB").arg(numBytes / (1024.0 * 1024.0), 0, 'f', 1);
}

QString formatDuration(double seconds)
{
    if (seconds < 0)
        seconds = 0;
    if (seconds < 10)
        return QStringLiteral("%1 秒").arg(seconds, 0, 'f', 1);
    const int secondsI = int(std::round(seconds));
    const int m = secondsI / 60;
    const int s = secondsI % 60;
    if (m <= 0)
        return QStringLiteral("%1 秒").arg(s);
    return QStringLiteral("%1 分 %2").arg(m).arg(s, 2, 10, QChar('0'));
}

int runGenerate(const QString& scdPath, const QString& outDir, const LabLogFn& log)
{
    LabLogFn lg = log ? log : noopLog;
    StepTimer timer(lg);
    lg(QStringLiteral("从 SCD 生成配置: %1").arg(scdPath));

    const auto devices = timer.run(QStringLiteral("生成本地配置(IEDList/SMCD/zip)"),
        [&]() { return ConfigGenerator::generate(scdPath, outDir); });

    const qint64 size = modelSizeBytes(outDir);
    lg(QStringLiteral("完成: %1 台装置 -> %2").arg(devices.size()).arg(outDir));
    lg(QStringLiteral("站级模型: %1（station.SMCD）；装置 genconfig.jar 预期 %2")
           .arg(formatMb(size), QString::fromUtf8(GENCONFIG_HINT_TEXT)));
    timer.summary(QStringLiteral("生成配置耗时"));
    return devices.size();
}

std::optional<double> runUpload(const QString& host, int maintainPort, const QString& outDir, bool waitGenconfig,
    int mmsPort, const LabLogFn& log)
{
    LabLogFn lg = log ? log : noopLog;
    const QString iedPath = QDir(outDir).absoluteFilePath(QStringLiteral("IEDList.xml"));
    const QString zipPath = QDir(outDir).absoluteFilePath(QStringLiteral("station.zip"));
    if (!QFileInfo::exists(iedPath) || !QFileInfo::exists(zipPath))
        throw std::runtime_error("缺少 IEDList 或 station.zip，请先生成配置");

    QFile iedFile(iedPath);
    iedFile.open(QIODevice::ReadOnly);
    const QByteArray ied = iedFile.readAll();
    iedFile.close();
    const int expectedDevices = countIedListDevices(ied);
    Q_UNUSED(expectedDevices);
    logIedListSubnets(ied, lg);
    QFile zipFile(zipPath);
    zipFile.open(QIODevice::ReadOnly);
    const QByteArray zipp = zipFile.readAll();
    zipFile.close();

    const QString modelMb = formatMb(modelSizeBytes(outDir));
    StepTimer timer(lg);

    Maintain104Config cfg;
    cfg.host = host;
    cfg.port = maintainPort;
    cfg.effect61850TimeoutMs = kEffect61850TimeoutMs;

    Iec104MaintainClient* client = timer.run(QStringLiteral("连接运维口 2405"), [&]() {
        lg(QStringLiteral("连接运维口 %1:%2 ...").arg(host).arg(maintainPort));
        if (!tcpReachable(host, maintainPort))
            lg(QStringLiteral("警告: %1:%2 TCP 暂不可达，仍将尝试 104 握手").arg(host).arg(maintainPort));
        auto* c = new Iec104MaintainClient(cfg);
        c->connectToHost();
        return c;
    });

    bool effectOk = false;
    try {
        timer.run(QStringLiteral("下装 IEDList.xml"),
            [&]() {
                client->downloadFile(QStringLiteral("/CONF/IEDList.xml"), ied, 1);
                return 0;
            });
        timer.run(QStringLiteral("下装 station.zip（模型 %1）").arg(modelMb),
            [&]() {
                client->downloadFile(QStringLiteral("/SMCD/station.zip"), zipp, 2);
                return 0;
            });
        // 大 zip 在装置侧可能仍在落盘/unzip；稍等再杀旧进程并生效，避免 INF=2 抢跑。
        if (zipp.size() >= 20 * 1024 * 1024) {
            const int settleMs = qMin(60000, 5000 + zipp.size() / (2 * 1024 * 1024) * 1000);
            lg(QStringLiteral("大模型下装后等待装置落盘/unzip %1s …").arg(settleMs / 1000.0, 0, 'f', 1));
            QThread::msleep(settleMs);
        }
        timer.run(QStringLiteral("结束旧 iec61850router ASDU0xCA INF=8"), [&]() {
            client->stopIec61850Router();
            return 0;
        });
        lg(QStringLiteral("已下装 SYS 补丁并下发 INF=8，等待 102 关闭…"));
        {
            const qint64 dropDeadline = QDateTime::currentMSecsSinceEpoch() + 30000;
            while (QDateTime::currentMSecsSinceEpoch() < dropDeadline && tcpReachable(host, mmsPort, 1500))
                QThread::msleep(500);
            if (tcpReachable(host, mmsPort, 1500))
                lg(QStringLiteral("警告: 30 秒内 102 仍在监听，仍下发 61850 生效"));
            else
                lg(QStringLiteral("102 已关闭，旧 iec61850router 已退出"));
        }
        {
            QElapsedTimer effectTimer;
            effectTimer.start();
            std::exception_ptr lastErr;
            for (int attempt = 0; attempt <= kEffect61850Retries; ++attempt) {
                try {
                    if (attempt == 0)
                        lg(QStringLiteral("▶ 配置生效 ASDU0xCA INF=2 …"));
                    else
                        lg(QStringLiteral("▶ 配置生效 ASDU0xCA INF=2 重试 %1/%2 …")
                                .arg(attempt)
                                .arg(kEffect61850Retries));
                    client->effect61850();
                    lastErr = nullptr;
                    effectOk = true;
                    break;
                } catch (const std::exception& ex) {
                    lastErr = std::current_exception();
                    lg(QStringLiteral("警告: INF=2 未获肯定应答：%1").arg(QString::fromUtf8(ex.what())));
                    if (attempt < kEffect61850Retries)
                        QThread::msleep(kEffect61850RetryGapMs);
                }
            }
            timer.add(QStringLiteral("配置生效 ASDU0xCA INF=2"), effectTimer.elapsed() / 1000.0);
            if (!effectOk) {
                if (waitGenconfig) {
                    lg(QStringLiteral(
                        "警告: INF=2 仍失败，但已勾选等待 genconfig；继续观测 102（装置可能已异步拉起 router）"));
                } else if (lastErr) {
                    std::rethrow_exception(lastErr);
                } else {
                    throw std::runtime_error("配置命令 INF=2 失败");
                }
            }
        }
        if (effectOk)
            lg(QStringLiteral("下装与生效完成（COT=0x14）"));
        lg(QStringLiteral("装置将跑 genconfig.jar（模型约 %1），预期 %2 后 102 才监听")
               .arg(modelMb, QString::fromUtf8(GENCONFIG_HINT_TEXT)));
    } catch (...) {
        client->close();
        delete client;
        throw;
    }
    client->close();
    delete client;

    std::optional<double> elapsed;
    if (waitGenconfig) {
        QElapsedTimer tw;
        tw.start();
        elapsed = waitForMmsPort(host, mmsPort, outDir, lg);
        if (elapsed.has_value()) {
            timer.add(QStringLiteral("装置 genconfig.jar+装载（至 102，模型 %1）").arg(modelMb), *elapsed);
            /* 102 刚起来立刻读工况（即使 preferSmcdFcda）会冲垮大站 router；对照改由 connect/GUI 做。 */
            lg(QStringLiteral("102 已监听，跳过立即读 dsCommState（避免打断大站 MMS）"));
        } else
            timer.add(QStringLiteral("装置 genconfig.jar+装载（超时未开 102）"), tw.elapsed() / 1000.0);
    }

    timer.summary(QStringLiteral("下装/生效/genconfig 耗时"));
    return elapsed;
}

int runMmsCheck(const QString& host, int mmsPort, MmsClientBridge* bridge, const LabLogFn& log)
{
    Q_UNUSED(bridge);
    LabLogFn lg = log ? log : noopLog;
    StepTimer timer(lg);

    const int rc = timer.run(QStringLiteral("检测 MMS(102)"), [&]() {
        if (!tcpReachable(host, mmsPort)) {
            lg(QStringLiteral("MMS 端口 %1:%2 不可达（router 可能仍在 genconfig）").arg(host).arg(mmsPort));
            return 1;
        }
        lg(QStringLiteral("MMS 端口 %1:%2 可达").arg(host).arg(mmsPort));

        QString cliPath = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("mms_master_cli.exe"));
        if (!QFileInfo::exists(cliPath)) {
            cliPath = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("../bin/mms_master_cli.exe"));
        }
        if (!QFileInfo::exists(cliPath)) {
            lg(QStringLiteral("未找到 mms_master_cli，仅完成 TCP 探测"));
            return 0;
        }

        QProcess proc;
        proc.setProgram(cliPath);
        proc.setWorkingDirectory(QFileInfo(cliPath).absolutePath());
        proc.setProcessChannelMode(QProcess::SeparateChannels);
#ifdef Q_OS_WIN
        proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
            args->flags |= CREATE_NO_WINDOW;
            args->startupInfo->dwFlags |= STARTF_USESHOWWINDOW;
            args->startupInfo->wShowWindow = SW_HIDE;
        });
#endif
        proc.start();
        if (!proc.waitForStarted(5000)) {
            lg(QStringLiteral("无法启动 mms_master_cli"));
            return 1;
        }

        const QJsonObject cmd{
            { QStringLiteral("cmd"), QStringLiteral("connect") },
            { QStringLiteral("host"), host },
            { QStringLiteral("port"), mmsPort },
        };
        proc.write(QJsonDocument(cmd).toJson(QJsonDocument::Compact) + '\n');

        bool connected = false;
        bool failed = false;
        const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + 30000;
        while (QDateTime::currentMSecsSinceEpoch() < deadline && !connected && !failed) {
            if (!proc.waitForReadyRead(500))
                continue;
            const QByteArray chunk = proc.readAllStandardOutput();
            const QList<QByteArray> lines = chunk.split('\n');
            for (QByteArray line : lines) {
                line = line.trimmed();
                if (line.isEmpty())
                    continue;
                QJsonParseError err;
                const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
                if (err.error != QJsonParseError::NoError || !doc.isObject())
                    continue;
                const QJsonObject obj = doc.object();
                const QString evt = obj.value(QStringLiteral("evt")).toString();
                if (evt == QStringLiteral("connected")) {
                    connected = true;
                    lg(QStringLiteral("MMS 已连接 SubStation"));
                } else if (evt == QStringLiteral("error")) {
                    failed = true;
                    lg(QStringLiteral("MMS 握手失败: %1").arg(obj.value(QStringLiteral("msg")).toString()));
                }
            }
        }

        proc.write(QJsonDocument(QJsonObject{ { QStringLiteral("cmd"), QStringLiteral("quit") } })
                       .toJson(QJsonDocument::Compact)
                + '\n');
        proc.waitForFinished(3000);
        if (proc.state() != QProcess::NotRunning)
            proc.kill();

        if (failed)
            return 1;
        if (!connected) {
            lg(QStringLiteral("MMS 连接超时"));
            return 1;
        }
        return 0;
    });

    timer.summary(QStringLiteral("MMS 检测耗时"));
    return rc;
}

int runFullPipeline(const QString& host, int maintainPort, const QString& scdPath, const QString& outDir,
    bool mmsCheck, bool waitGenconfig, int mmsPort, MmsClientBridge* bridge, const LabLogFn& log)
{
    LabLogFn lg = log ? log : noopLog;
    QElapsedTimer total;
    total.start();
    runGenerate(scdPath, outDir, lg);
    runUpload(host, maintainPort, outDir, waitGenconfig, mmsPort, lg);
    int rc = 0;
    if (mmsCheck)
        rc = runMmsCheck(host, mmsPort, bridge, lg);
    lg(QStringLiteral("—— 一键全流程合计: %1 ——").arg(formatDuration(total.elapsed() / 1000.0)));
    return rc;
}

} // namespace LabOps
