#include "CjSkuMappingStore.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>

CjSkuMappingStore::CjSkuMappingStore(QDir workingDir)
    : m_workingDir(std::move(workingDir))
{
}

void CjSkuMappingStore::setWorkingDir(const QDir &workingDir)
{
    m_workingDir = workingDir;
}

QString CjSkuMappingStore::filePath() const
{
    return m_workingDir.filePath(QStringLiteral("fbm/cj_sku_mappings.json"));
}

bool CjSkuMappingStore::load(QString *errorOut)
{
    if (errorOut) errorOut->clear();
    m_bySkuLower.clear();

    const QString path = filePath();
    if (!QFileInfo::exists(path))
        return true;

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (errorOut) *errorOut = QStringLiteral("Cannot open %1").arg(path);
        return false;
    }

    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        if (errorOut) *errorOut = QStringLiteral("Invalid JSON in %1: %2").arg(path, pe.errorString());
        return false;
    }

    const QJsonObject mapObj = doc.object().value(QStringLiteral("mappings")).toObject();
    for (auto it = mapObj.constBegin(); it != mapObj.constEnd(); ++it) {
        const QJsonObject o = it.value().toObject();
        CjSkuMapping m;
        m.amazonSku    = o.value(QStringLiteral("amazonSku")).toString(it.key()).trimmed();
        m.cjVid        = o.value(QStringLiteral("cjVid")).toString().trimmed();
        m.cjVariantSku = o.value(QStringLiteral("cjVariantSku")).toString().trimmed();
        m.cjPid        = o.value(QStringLiteral("cjPid")).toString().trimmed();
        m.cjSpu        = o.value(QStringLiteral("cjSpu")).toString().trimmed();
        m.variantLabel = o.value(QStringLiteral("variantLabel")).toString().trimmed();
        if (!m.amazonSku.isEmpty() && m.isValid())
            m_bySkuLower.insert(m.amazonSku.toLower(), m);
    }
    return true;
}

bool CjSkuMappingStore::save(QString *errorOut) const
{
    if (errorOut) errorOut->clear();
    const QString path = filePath();
    QDir().mkpath(QFileInfo(path).absolutePath());

    QJsonObject mapObj;
    for (auto it = m_bySkuLower.constBegin(); it != m_bySkuLower.constEnd(); ++it) {
        const CjSkuMapping &m = it.value();
        mapObj.insert(m.amazonSku, QJsonObject{
            {QStringLiteral("amazonSku"),    m.amazonSku},
            {QStringLiteral("cjVid"),        m.cjVid},
            {QStringLiteral("cjVariantSku"), m.cjVariantSku},
            {QStringLiteral("cjPid"),        m.cjPid},
            {QStringLiteral("cjSpu"),        m.cjSpu},
            {QStringLiteral("variantLabel"), m.variantLabel},
        });
    }

    QJsonObject root{
        {QStringLiteral("version"),  1},
        {QStringLiteral("mappings"), mapObj},
    };

    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (errorOut) *errorOut = QStringLiteral("Cannot write %1").arg(path);
        return false;
    }
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!f.commit()) {
        if (errorOut) *errorOut = QStringLiteral("Failed to commit %1").arg(path);
        return false;
    }
    return true;
}

bool CjSkuMappingStore::contains(const QString &amazonSku) const
{
    return m_bySkuLower.contains(amazonSku.trimmed().toLower());
}

CjSkuMapping CjSkuMappingStore::mappingFor(const QString &amazonSku) const
{
    return m_bySkuLower.value(amazonSku.trimmed().toLower());
}

void CjSkuMappingStore::setMapping(const CjSkuMapping &mapping)
{
    const QString key = mapping.amazonSku.trimmed().toLower();
    if (key.isEmpty())
        return;
    if (!mapping.isValid()) {
        m_bySkuLower.remove(key);
        return;
    }
    CjSkuMapping copy = mapping;
    copy.amazonSku = mapping.amazonSku.trimmed();
    m_bySkuLower.insert(key, copy);
}

void CjSkuMappingStore::removeMapping(const QString &amazonSku)
{
    m_bySkuLower.remove(amazonSku.trimmed().toLower());
}

QStringList CjSkuMappingStore::amazonSkusForCj(const QString &cjVid,
                                               const QString &cjVariantSku) const
{
    QStringList out;
    const QString vLow = cjVid.trimmed().toLower();
    const QString sLow = cjVariantSku.trimmed().toLower();
    for (auto it = m_bySkuLower.constBegin(); it != m_bySkuLower.constEnd(); ++it) {
        const CjSkuMapping &m = it.value();
        const bool matchVid = !vLow.isEmpty() && m.cjVid.toLower() == vLow;
        const bool matchSku = !sLow.isEmpty() && m.cjVariantSku.toLower() == sLow;
        if (matchVid || matchSku)
            out << m.amazonSku;
    }
    return out;
}

QString CjSkuMappingStore::extractCjSpu(const QString &skuOrParent)
{
    // Standard 15-char CJ compact variant SKU: e.g. CJYD238692705EV -> SPU is CJYD2386927
    // (CJ + 2 letters + 7 digits = 11 chars, followed by 2-digit variant index + 2 checksum letters).
    static const QRegularExpression compactVariantRe(
        QStringLiteral("(CJ[A-Z]{2}\\d{7})\\d{2}[A-Z]{2}\\b"),
        QRegularExpression::CaseInsensitiveOption);
    const auto cm = compactVariantRe.match(skuOrParent);
    if (cm.hasMatch())
        return cm.captured(1).toUpper();

    // Parent or dash-delimited CJ SPU: e.g. P-CJNS2564799-MJHEELS, CJBHNSNS03843-BLACK-VELVET-46.
    static const QRegularExpression spuRe(QStringLiteral("(CJ[A-Z]{2,8}\\d+)"),
                                          QRegularExpression::CaseInsensitiveOption);
    const auto m = spuRe.match(skuOrParent);
    return m.hasMatch() ? m.captured(1).toUpper() : QString{};
}
