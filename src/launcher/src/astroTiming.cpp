#include "astroTiming.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDebug>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxyFactory>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>

namespace AstroTiming {
namespace {

constexpr auto kSourceUrl =
    "https://raw.githubusercontent.com/KytyPS5/KytyPS5-Modules/"
    "4a3dbb85a7c08bf70210f487b2ace9edc7da638c/patches/json/"
    "PPSA21567_01_019_000_Astro_Bot_1.json";
constexpr auto kSourceSha = "f44b7dd37e5b220a8d116eafd2dd97fd26353e1613b5cea8598fd89001ce6bfb";
constexpr auto kPlanName = "Astro Bot 01.019.000: stock timing at 30 FPS or above, delta time +1.5% below";
constexpr qint64 kMaxSize = 1024 * 1024;

struct Edit {
    qsizetype mod;
    const char* offset;
    qsizetype byte_index;
    const char* replacement;
};
struct ExtraWrite {
    const char* offset;
    const char* bytes;
};

constexpr auto kPlanSha = "689582297e27a0793cbf2bda02fa56583f794d602912fdcd55241b6dc51a5d25";
// Only KytyPlus timing edits. Community byte sequences are sourced separately.
constexpr Edit kEdits[] = {
    {0, "0x12000a00", 0x163, "e918220000909090"},
    {0, "0x12000a00", 0x24c, "e9d721000090909090909090"},
    {0, "0x12000d08", 0x1f, "e9702000009090"},
    {0, "0x12000d08", 0x38, "e96c2000009090"},
    {2, "0x12002d00", 0x20, "f9c5925f2cf9a53f"},
    {2, "0x12003300", 0x16, "e9abfaffff9090"},
    {2, "0x12003300", 0x1d, "751d"},
    {2, "0x12004000", 0x74, "e962edffff9090"},
    {2, "0x12006000", 0x18, "e9d3cdffff9090"},
};
constexpr ExtraWrite kExtraWrites[] = {
    {"0x12002d80",
     "c5f92e05900000000f960591000000c5fb102d89e0ffffe9cfddffff803ddde0ffff007507803d74"
     "00000000e97ddfffff803dc8e0ffff007507803d5f00000000e981dfffff803db3e0ffff00750780"
     "3d4a00000000e942050000803d9ee0ffff007507803d3500000000e98b120000803d89e0ffff0075"
     "07803d2000000000e91a320000cccccccccccccccccccccccccccccccccccccc111111111111a13f"
     "01"},
    {"0x12002e28",
     "803d51e0ffff007511803de8ffffff007508c5eb591526000000c5eb5acac5fa110dbadfffffe905"
     "deffffcccccccccccccccccccccccccccccccccccccccccc3d0ad7a3703df03f"},
};

bool HasHash(const QByteArray& data, const char* expected) {
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex() == expected;
}

QByteArray Download() {
    QNetworkAccessManager network;
    const QUrl url(QString::fromLatin1(kSourceUrl));
    const auto proxies = QNetworkProxyFactory::systemProxyForQuery(QNetworkProxyQuery(url));
    if (!proxies.isEmpty()) {
        network.setProxy(proxies.first());
    }
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::SameOriginRedirectPolicy);
    auto* reply = network.get(request);
    reply->setReadBufferSize(kMaxSize + 1);

    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, reply, &QNetworkReply::abort);
    QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply]() {
        if (reply->bytesAvailable() > kMaxSize) {
            reply->abort();
        }
    });
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    if (!reply->isFinished()) {
        timer.start(4000);
        loop.exec(QEventLoop::ExcludeUserInputEvents);
    }
    if (reply->error() != QNetworkReply::NoError || reply->bytesAvailable() > kMaxSize) {
        qInfo().noquote() << "Astro Bot adaptive timing download unavailable:" << reply->errorString();
        return {};
    }
    return reply->readAll();
}

} // namespace

bool Matches(const QString& title, const QString& version, const QString& executable) {
    return title.compare(QStringLiteral("PPSA21567"), Qt::CaseInsensitive) == 0 &&
           version == QStringLiteral("01.019.000") &&
           executable.compare(QStringLiteral("eboot.bin"), Qt::CaseInsensitive) == 0;
}

QByteArray MakePlan(const QByteArray& source) {
    if (!HasHash(source, kSourceSha)) {
        return {};
    }
    auto root = QJsonDocument::fromJson(source).object();
    if (!Matches(root.value("id").toString(), root.value("version").toString(),
                 root.value("process").toString())) {
        return {};
    }

    const auto original = root.value("mods").toArray();
    QJsonArray mods;
    // Timer, manual override, and required physics/stability fixes. No graphics/video mods.
    for (const int index : {2, 4, 15}) {
        auto mod = original.at(index).toObject();
        mod.insert("enabled", true);
        mods.append(mod);
    }
    for (const auto& edit : kEdits) {
        auto mod = mods.at(edit.mod).toObject();
        auto memory = mod.value("memory").toArray();
        bool found = false;
        for (qsizetype index = 0; index < memory.size(); ++index) {
            auto write = memory.at(index).toObject();
            if (write.value("offset").toString() != QString::fromLatin1(edit.offset)) {
                continue;
            }
            auto hex = write.value("on").toString();
            const auto replacement = QString::fromLatin1(edit.replacement);
            if (edit.byte_index * 2 + replacement.size() > hex.size()) {
                return {};
            }
            hex.replace(edit.byte_index * 2, replacement.size(), replacement);
            write.insert("on", hex);
            memory[index] = write;
            found = true;
            break;
        }
        if (!found) {
            return {};
        }
        mod.insert("memory", memory);
        mods[edit.mod] = mod;
    }
    auto mod = mods.at(0).toObject();
    auto memory = mod.value("memory").toArray();
    for (const auto& extra : kExtraWrites) {
        const auto hex = QString::fromLatin1(extra.bytes);
        memory.append(QJsonObject {
            {"offset", QString::fromLatin1(extra.offset)},
            {"on", hex}, {"off", QString(hex.size(), u'0')},
        });
    }
    mod.insert("memory", memory);
    mods[0] = mod;
    root.insert("mods", mods);
    root.insert("name", QString::fromLatin1(kPlanName));
    const auto plan = QJsonDocument(root).toJson(QJsonDocument::Compact);
    return HasHash(plan, kPlanSha) ? plan : QByteArray();
}

QString FindOrPrepare() {
    const auto cache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (cache.isEmpty() || !QDir().mkpath(cache)) {
        return {};
    }
    const auto path = QDir(cache).filePath(QStringLiteral("astro-timing.PPSA21567.01.019.000.json"));
    {
        QFile saved(path);
        if (saved.open(QIODevice::ReadOnly) && saved.size() <= kMaxSize &&
            HasHash(saved.readAll(), kPlanSha)) {
            return path;
        }
    }
    const auto plan = MakePlan(Download());
    if (plan.isEmpty()) {
        return {};
    }
    QSaveFile saved(path);
    if (!saved.open(QIODevice::WriteOnly) || saved.write(plan) != plan.size() || !saved.commit()) {
        return {};
    }
    return path;
}

} // namespace AstroTiming
