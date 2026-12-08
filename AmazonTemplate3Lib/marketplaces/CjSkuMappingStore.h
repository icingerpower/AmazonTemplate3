#ifndef CJSKUMAPPINGSTORE_H
#define CJSKUMAPPINGSTORE_H

#include <QDir>
#include <QHash>
#include <QString>

// Manual + persisted mapping from an Amazon seller SKU to a CJ Dropshipping
// product variant (vid + variantSku), stored in {workingDir}/fbm/cj_sku_mappings.json.
struct CjSkuMapping {
    QString amazonSku;
    QString cjVid;
    QString cjVariantSku;
    QString cjPid;
    QString cjSpu;
    QString variantLabel; // e.g. "Black / 44"

    bool isValid() const { return !cjVid.trimmed().isEmpty() || !cjVariantSku.trimmed().isEmpty(); }
    QString displayText() const
    {
        if (!cjVariantSku.isEmpty() && !variantLabel.isEmpty())
            return cjVariantSku + QStringLiteral(" (") + variantLabel + QLatin1Char(')');
        if (!cjVariantSku.isEmpty())
            return cjVariantSku;
        return cjVid;
    }
};

class CjSkuMappingStore
{
public:
    explicit CjSkuMappingStore(QDir workingDir = {});

    void setWorkingDir(const QDir &workingDir);
    QString filePath() const;

    bool load(QString *errorOut = nullptr);
    bool save(QString *errorOut = nullptr) const;

    bool contains(const QString &amazonSku) const;
    CjSkuMapping mappingFor(const QString &amazonSku) const;
    void setMapping(const CjSkuMapping &mapping);
    void removeMapping(const QString &amazonSku);

    // Reverse lookup: find Amazon SKUs mapped to a CJ vid or variantSku.
    QStringList amazonSkusForCj(const QString &cjVid, const QString &cjVariantSku) const;

    const QHash<QString, CjSkuMapping> &all() const { return m_bySkuLower; }

    // Extract canonical CJ SPU token (e.g. "CJNS2564799") from an Amazon SKU or parent SKU.
    static QString extractCjSpu(const QString &skuOrParent);

private:
    QDir m_workingDir;
    QHash<QString, CjSkuMapping> m_bySkuLower;
};

#endif // CJSKUMAPPINGSTORE_H
