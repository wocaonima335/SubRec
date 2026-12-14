#include "subtitle_models_tests.h"
#include "stream_fixture.h"

void SubtitleModelsTests::stream_manifest_and_terms()
{
    TestEnv env;
    const auto manager = env.makeManager();
    const auto rows = manager->property("streamModels").toList();
    QCOMPARE(rows.size(), 1);
    const auto info = rows.first().toMap();
    QCOMPARE(info["modelId"].toString(), QString("streaming-paraformer-bilingual-zh-en-int8"));
    QCOMPARE(info["role"].toString(), QString("stream"));
    QCOMPARE(info["kind"].toString(), QString("paraformer"));
    QCOMPARE(info["downloadState"].toString(), QString("notInstalled"));
    QVERIFY(!info["licenseAccepted"].toBool());
    const auto terms = info["licenseText"].toString();
    QVERIFY(terms.contains("FunASR Model Open Source License Agreement"));
    QVERIFY(terms.contains("Version 2.0, January 2004"));
    QVERIFY(terms.contains("保留相关模型名称"));
    QVERIFY(terms.contains(info["attribution"].toString()));
    QVERIFY(terms.contains("speech_paraformer_asr_nat-zh-cn-16k-common-vocab8404-online"));
    QVERIFY(terms.contains("ONNX 转换：k2-fsa / csukuangfj"));
    QCOMPARE(info["licenseSha256"].toString(),
             QString("7dba975a2069691db4992b0592d70828b330d2f8a30a71450f4e152a554e84f8"));
    const auto root = QJsonDocument::fromJson(readFileAll(":/subtitle/models/models.json")).object();
    const auto model = root["streamModels"].toArray().first().toObject();
    QCOMPARE(model["is_final"].toInt(), 1);
    QCOMPARE(model["num_threads"].toInt(), 1);
    QCOMPARE(model["decoding"].toString(), QString("greedy_search"));
    const auto files = model["files"].toArray();
    QCOMPARE(files.size(), 3);
    const QStringList names{"encoder.int8.onnx", "decoder.int8.onnx", "tokens.txt"};
    const QList<int> sizes{165462184, 71664561, 75756};
    const QStringList hashes{"81a70226a8934e6ed92aa1d4fc486b428b5398e2f2619ed4897b7294cab90e9a",
                             "f3cca9f77bb9d93c8fcbfb63ae617b6b1ee96818df3aa3b151c40658fe38594f",
                             "59aba8873a2ed1e122c25fee421e25f283b63290efbde85c1f01a853d83cb6e6"};
    for (int index = 0; index < files.size(); ++index) {
        const auto file = files[index].toObject();
        QCOMPARE(file["name"].toString(), names[index]);
        QCOMPARE(file["size"].toInt(), sizes[index]);
        QCOMPARE(file["sha256"].toString(), hashes[index]);
        const auto path = QString("/csukuangfj/sherpa-onnx-streaming-paraformer-bilingual-zh-en/resolve/"
                                  "8e40c43232a1c5c66c82111efc5820d3accca11b/") + names[index];
        QCOMPARE(file["urls"].toArray(), (QJsonArray{"https://huggingface.co" + path, "https://hf-mirror.com" + path}));
    }
}

void SubtitleModelsTests::stream_download_lifecycle()
{
    StreamModelFixture fixture;
    QVERIFY(fixture.setup());
    QStringList phases;
    auto observe = [&] {
        const auto phase = fixture.info().value("downloadState").toString();
        if (phases.isEmpty() || phases.last() != phase)
            phases.append(phase);
    };
    observe();
    connect(fixture.manager.get(), &ModelManager::modelsChanged, fixture.manager.get(), observe);
    QVERIFY(fixture.install(fixture.streamId));
    QCOMPARE(phases, (QStringList{"notInstalled", "downloading", "ready"}));
    const auto request = fixture.manager->engineRequestFor(fixture.streamId);
    QVERIFY(request && request->stream);
    QCOMPARE(request->stream->engineId, std::string("sherpa-onnx"));
    QCOMPARE(request->stream->kind, std::string("paraformer"));
    QCOMPARE(request->stream->threads, 1);
    QCOMPARE(request->stream->modelId, fixture.streamId.toStdString());
    QCOMPARE(readFileAll(fixture.installed("tokens.txt")), readFileAll(fixture.source("tokens.txt")));
    fixture.manager = fixture.env.makeManager(fixture.manifest);
    QCOMPARE(fixture.info()["downloadState"].toString(), QString("ready"));
    QVERIFY(fixture.manager->engineRequestFor(fixture.streamId));
    QVERIFY(fixture.manager->remove(fixture.streamId).isEmpty());
    QCOMPARE(fixture.info()["downloadState"].toString(), QString("notInstalled"));
    QVERIFY(!fixture.manager->engineRequestFor(fixture.streamId));
}

void SubtitleModelsTests::stream_license_required()
{
    StreamModelFixture fixture;
    QVERIFY(fixture.setup());
    QSignalSpy failure(fixture.manager.get(), &ModelManager::downloadFailed);
    fixture.manager->acceptLicense(fixture.streamId, "old-version");
    fixture.manager->requestDownload(fixture.streamId);
    QCOMPARE(failure.size(), 1);
    QVERIFY(failure.first()[1].toString().contains("许可"));
    QVERIFY(!QFileInfo::exists(fixture.env.root.filePath(fixture.streamId)));
    QVERIFY(!fixture.manager->engineRequestFor(fixture.streamId));
    QVERIFY(fixture.install(fixture.streamId));
    const auto store = fixture.env.root.filePath("license-accepted.json");
    QVERIFY(readFileAll(store).contains(fixture.info()["licenseSha256"].toString().toLatin1()));
    QVERIFY(fixture.write(store, QJsonDocument(QJsonObject{{fixture.streamId, "1.1"}}).toJson()));
    fixture.manager = fixture.env.makeManager(fixture.manifest);
    QVERIFY(!fixture.info()["licenseAccepted"].toBool());
    QVERIFY(!fixture.manager->engineRequestFor(fixture.streamId));
}

static void checkStreamFailure(const QString &filename, bool sameSize)
{
    StreamModelFixture fixture;
    QVERIFY(fixture.setup());
    auto bytes = readFileAll(fixture.source(filename));
    QVERIFY(bytes.size() > 1);
    if (sameSize) {
        bytes[0] ^= 1;
        QVERIFY(QDir().mkpath(fixture.env.root.filePath(fixture.streamId)));
        QVERIFY(fixture.write(fixture.installed(filename), bytes));
    } else {
        bytes.chop(1);
    }
    QVERIFY(fixture.write(fixture.source(filename), bytes));
    QSignalSpy failure(fixture.manager.get(), &ModelManager::downloadFailed);
    fixture.manager->acceptLicense(fixture.streamId, fixture.info()["licenseVersion"].toString());
    fixture.manager->requestDownload(fixture.streamId);
    QCOMPARE(fixture.info()["downloadState"].toString(), QString("downloading"));
    QVERIFY(!fixture.manager->engineRequestFor(fixture.streamId));
    QTRY_COMPARE_WITH_TIMEOUT(failure.size(), 1, 3000);
    QCOMPARE(fixture.info()["downloadState"].toString(), QString("failed"));
    QVERIFY(failure.first()[1].toString().contains(filename));
    QVERIFY(!QFileInfo::exists(fixture.installed(filename)));
    QVERIFY(!QFileInfo::exists(fixture.installed(filename + ".part")));
    QVERIFY(!QFileInfo::exists(fixture.installed("installed.json")));
    QVERIFY(!fixture.manager->engineRequestFor(fixture.streamId));
}

void SubtitleModelsTests::stream_download_sha_failure()
{
    checkStreamFailure("decoder.int8.onnx", true);
}

void SubtitleModelsTests::stream_download_size_failure()
{
    checkStreamFailure("tokens.txt", false);
}

void SubtitleModelsTests::stream_installed_stale()
{
    StreamModelFixture fixture;
    QVERIFY(fixture.setup());
    QVERIFY(fixture.install(fixture.mainId));
    for (const auto &target : {"encoder.int8.onnx", "tokens.txt", "installed.json"}) {
        QVERIFY(fixture.install(fixture.streamId));
        const auto path = fixture.installed(target);
        if (QString(target) == "encoder.int8.onnx") {
            QVERIFY(QFile::remove(path));
        } else if (QString(target) == "tokens.txt") {
            QVERIFY(fixture.write(path, "short"));
        } else {
            auto marker = QJsonDocument::fromJson(readFileAll(path)).object();
            marker["files"] = QJsonArray{};
            QVERIFY(fixture.write(path, QJsonDocument(marker).toJson()));
        }
        QVERIFY(!fixture.manager->engineRequestFor(fixture.streamId));
        QCOMPARE(fixture.info()["status"].toString(), QString("stale"));
        QCOMPARE(fixture.info()["downloadState"].toString(), QString("failed"));
        const auto primary = fixture.manager->engineRequestFor(fixture.mainId);
        QVERIFY(primary && !primary->stream);
    }
}
