#pragma once

#include "test_support.h"

struct StreamModelFixture {
    TestEnv env;
    QString manifest;
    QString streamId;
    QString mainId;
    std::unique_ptr<ModelManager> manager;

    static bool write(const QString &path, const QByteArray &bytes)
    {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    }

    QString source(const QString &name) const { return env.work.filePath("streamModels-" + name); }
    QString installed(const QString &name) const { return env.root.filePath(streamId + '/' + name); }

    QVariantMap info() const
    {
        return findRow(manager->property("streamModels").toList(), streamId);
    }

    bool setup()
    {
        auto catalog = QJsonDocument::fromJson(readFileAll(":/subtitle/models/models.json")).object();
        for (const QString &group : {QStringLiteral("models"), QStringLiteral("streamModels")}) {
            const auto entries = catalog.value(group).toArray();
            if (entries.isEmpty())
                return false;
            auto entry = entries.first().toObject();
            QJsonArray localFiles;
            for (const auto &value : entry.value("files").toArray()) {
                const auto name = value.toObject().value("name").toString();
                const auto path = env.work.filePath(group + '-' + name);
                const auto bytes = (group + name).toUtf8().repeated(16);
                if (!write(path, bytes))
                    return false;
                localFiles.append(QJsonObject{{"name", name}, {"size", bytes.size()},
                    {"sha256", QString::fromLatin1(sha256HexOf(bytes))},
                    {"urls", QJsonArray{QUrl::fromLocalFile(path).toString()}}});
            }
            entry["files"] = localFiles;
            catalog[group] = QJsonArray{entry};
        }
        mainId = catalog["models"].toArray().first().toObject()["modelId"].toString();
        streamId = catalog["streamModels"].toArray().first().toObject()["modelId"].toString();
        manifest = env.work.filePath("manifest.json");
        if (!write(manifest, QJsonDocument(catalog).toJson()))
            return false;
        manager = env.makeManager(manifest);
        return !info().isEmpty() && !manager->models().isEmpty();
    }

    bool install(const QString &id)
    {
        const auto row = id == streamId ? info() : findRow(manager->models(), id);
        QSignalSpy finished(manager.get(), &ModelManager::downloadFinished);
        QSignalSpy failed(manager.get(), &ModelManager::downloadFailed);
        manager->acceptLicense(id, row.value("licenseVersion").toString());
        manager->requestDownload(id);
        return waitForGrowth(finished, failed, 0, 0, 3000) && finished.size() == 1;
    }
};
