#pragma GCC optimize("O1")
#include "CjInventorySource.h"

#include "AbstractApiSettingsSection.h"
#include "CjSkuMappingStore.h"
#include "apis/CjDropshippingApi.h"
#include "secrets/CredentialManager.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QSet>
#include <QSettings>

CjInventorySource::CjInventorySource(const QString &apiKey,
                                     const QString &defaultStorageId,
                                     const QDir &workingDir)
    : m_api(new CjDropshippingApi(apiKey))
    , m_storageId(defaultStorageId.trimmed())
    , m_workingDir(workingDir)
{
    if (!m_workingDir.path().isEmpty() && m_workingDir.path() != QLatin1String("."))
        m_api->setCacheDir(QDir(m_workingDir.filePath(QStringLiteral("cache/cj"))));
}

CjInventorySource::~CjInventorySource()
{
    delete m_api;
}

QString CjInventorySource::lastError() const
{
    return !m_lastError.isEmpty() ? m_lastError : (m_api ? m_api->lastError() : QString{});
}

void CjInventorySource::clearLastError()
{
    m_lastError.clear();
    if (m_api)
        m_api->clearLastError();
}

QCoro::Task<void> CjInventorySource::fetchAllInventory(QStringList filterSkus,
                                                       QList<StockRecord> *out,
                                                       ProgressFn onProgress)
{
    if (out) out->clear();
    clearLastError();
    if (!out)
        co_return;

    if (onProgress)
        onProgress(QStringLiteral("Fetching CJ Dropshipping private inventory…"));

    QList<CjDropshippingApi::PrivateStock> cjStock;
    co_await m_api->fetchPrivateInventory(m_storageId, {}, &cjStock);
    if (!m_api->lastError().isEmpty()) {
        m_lastError = m_api->lastError();
        co_return;
    }

    CjSkuMappingStore mappings(m_workingDir);
    if (!m_workingDir.path().isEmpty() && m_workingDir.path() != QLatin1String("."))
        mappings.load();

    QSet<QString> wantedLower;
    for (const QString &s : filterSkus) {
        if (!s.trimmed().isEmpty())
            wantedLower.insert(s.trimmed().toLower());
    }

    QHash<QString, StockRecord> bySkuLower;
    QSet<QString> seenUids;
    for (const auto &ps : cjStock) {
        if (!ps.uid.isEmpty()) {
            if (seenUids.contains(ps.uid))
                continue;
            seenUids.insert(ps.uid);
        }
        if (ps.available <= 0)
            continue;
        QStringList targetSkus = mappings.amazonSkusForCj(ps.vid, ps.sku);
        if (targetSkus.isEmpty() && !ps.sku.isEmpty())
            targetSkus << ps.sku;

        QSet<QString> creditedKeys;
        for (const QString &sku : targetSkus) {
            const QString key = sku.trimmed().toLower();
            if (key.isEmpty() || creditedKeys.contains(key))
                continue;
            creditedKeys.insert(key);
            if (!wantedLower.isEmpty() && !wantedLower.contains(key))
                continue;
            StockRecord &rec = bySkuLower[key];
            if (rec.sku.isEmpty()) {
                rec.sku         = sku.trimmed();
                rec.available   = 0;
                rec.inbound     = 0;
                rec.productName = ps.productName;
            }
            rec.available += ps.available;
        }
    }

    for (auto it = bySkuLower.constBegin(); it != bySkuLower.constEnd(); ++it)
        out->append(it.value());
}

QCoro::Task<void> CjInventorySource::fetchInventory(QStringList skus,
                                                    QList<StockRecord> *out,
                                                    ProgressFn onProgress)
{
    co_await fetchAllInventory(std::move(skus), out, std::move(onProgress));
}

QCoro::Task<void> CjInventorySource::fetchSalesUnits(QString, int, int *out)
{
    if (out) *out = -1;
    co_return;
}

QCoro::Task<void> CjInventorySource::fetchTracking(QString, TrackingInfo *out)
{
    if (out) *out = {};
    m_lastError = QStringLiteral("CJ Dropshipping outbound tracking lookup is not implemented yet.");
    co_return;
}

QJsonObject CjInventorySource::previewFulfillmentOrder(FulfillmentRequest request) const
{
    QJsonArray items;
    for (const auto &it : request.items) {
        items.append(QJsonObject{
            {QStringLiteral("sku"),      it.sku},
            {QStringLiteral("quantity"), it.quantity},
        });
    }
    return QJsonObject{
        {QStringLiteral("provider"),    ID},
        {QStringLiteral("storageId"),   m_storageId},
        {QStringLiteral("orderNumber"), request.fulfillmentOrderId},
        {QStringLiteral("items"),       items},
    };
}

QCoro::Task<bool> CjInventorySource::createFulfillmentOrder(FulfillmentRequest)
{
    m_lastError = QStringLiteral("CJ Dropshipping outbound fulfillment is not implemented yet.");
    co_return false;
}

QList<AbstractInventorySource *> CjInventorySourceFactory::createInstances(QSettings *settings) const
{
    QList<AbstractInventorySource *> out;
    if (!settings)
        return out;

    const QString fallback = settings->value(CjSettingsSection::KEY_API_KEY).toString();
    const QString apiKey = CredentialManager::lookup(
        QStringLiteral("AmazonTemplate3"), CjSettingsSection::KEY_API_KEY, fallback).trimmed();
    if (apiKey.isEmpty())
        return out;

    const QString storageId = settings->value(CjSettingsSection::KEY_STORAGE_ID).toString().trimmed();
    QDir workDir;
    const QString iniPath = settings->fileName();
    if (!iniPath.isEmpty())
        workDir = QFileInfo(iniPath).dir();

    out << new CjInventorySource(apiKey, storageId, workDir);
    return out;
}
