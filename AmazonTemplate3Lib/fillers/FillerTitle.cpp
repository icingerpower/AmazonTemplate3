#include "../../common/openai/OpenAi2.h"

#include "TemplateFiller.h"
#include "AttributeFlagsTable.h"
#include "FillerSize.h"

#include "FillerTitle.h"
#include "TitleTranslation.h"
#include "AiFailureTable.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

bool FillerTitle::canFill(const TemplateFiller *templateFiller, const Attribute *attribute, const QString &marketplaceFrom, const QString &fieldIdFrom) const
{
    return fieldIdFrom.startsWith("item_name");
}

QCoro::Task<void> FillerTitle::fill(
        TemplateFiller *templateFiller
        , const QHash<QString, QHash<QString, QSet<QString>>> &parentSku_variation_skus
        , const QString &marketplaceFrom
        , const QString &marketplaceTo
        , const QString &fieldIdFrom
        , const QString &fieldIdTo
        , const Attribute *attribute
        , const QString &productTypeFrom
        , const QString &productTypeTo
        , const QString &countryCodeFrom
        , const QString &langCodeFrom
        , const QString &countryCodeTo
        , const QString &langCodeTo
        , const QHash<QString, QHash<QString, QString>> &countryCode_langCode_keywords
        , const QHash<QString, QHash<QString, QHash<QString, QString>>> &skuPattern_countryCode_langCode_keywords
        , Gender gender
        , Age age
        , const QHash<QString, QHash<QString, QString>> &sku_fieldId_fromValues
        , const QHash<QString, QMap<QString, QString>> &sku_attribute_valuesForAi
        , const QHash<QString, QHash<QString, QString>> &sku_fieldId_toValuesFrom
        , QHash<QString, QHash<QString, QString>> &sku_fieldId_toValueslangCommon
        , QHash<QString, QHash<QString, QString>> &sku_fieldId_toValues) const
{
    const auto &titleFrom_skus = _get_titleFrom_skus(
                sku_fieldId_fromValues, fieldIdFrom);

    for (auto it = sku_fieldId_fromValues.cbegin();
         it != sku_fieldId_fromValues.cend(); ++it)
    {
        const auto &sku = it.key();
        if (it.value().contains(fieldIdFrom))
        {
            if (countryCodeFrom == countryCodeTo && langCodeFrom == langCodeTo)
            {
                sku_fieldId_toValues[sku][fieldIdTo] = sku_fieldId_fromValues[sku][fieldIdFrom];
            }
            QString titleFromFull = it.value()[fieldIdFrom].trimmed();
            _fixTitleFormat(titleFromFull);
            QString titleFrom = TitleTranslation::splitTitle(titleFromFull).body;
            if (!sku_fieldId_toValueslangCommon[sku].contains(fieldIdTo))
            {
                if (sku_fieldId_toValueslangCommon[sku].contains(fieldIdFrom))
                {
                    recordAllMarketplace(
                                templateFiller
                                , marketplaceTo
                                , fieldIdTo
                                , sku_fieldId_toValueslangCommon[sku]
                                , sku_fieldId_toValueslangCommon[sku][fieldIdFrom]);
                }
                else if (langCodeFrom == langCodeTo)
                {
                    recordAllMarketplace(
                                templateFiller
                                , marketplaceTo
                                , fieldIdTo
                                , sku_fieldId_toValueslangCommon[sku]
                                , titleFrom);
                }
            }
            if (!sku_fieldId_toValueslangCommon[sku].contains(fieldIdTo))
            {
                const QString settingsFileName = "aiTitleTranslations.ini";
                auto stepTranslation = TitleTranslation::createStep(titleFrom, langCodeTo);
                stepTranslation->onLastError = [templateFiller, marketplaceTo, countryCodeTo, countryCodeFrom, fieldIdTo](const QString &reply, QNetworkReply::NetworkError networkError, const QString &lastWhy) -> bool
                {
                    QString errorMsg = QString("NetworkError: %1 | Reply: %2 | Error: %3")
                            .arg(QString::number(networkError), reply, lastWhy);
                    templateFiller->aiFailureTable()->recordError(marketplaceTo, countryCodeTo, countryCodeFrom, fieldIdTo, errorMsg);
                    return true; 
                };
                QString titleTranslated;
                
                auto parseAndSetTitle = [&](const QString &jsonReply) -> bool {
                    if (stepTranslation->validateBestReply(jsonReply, ""))
                    {
                        QJsonDocument doc = QJsonDocument::fromJson(jsonReply.toUtf8());
                        titleTranslated = doc.object().value("translation").toString().trimmed();
                        return true;
                    }
                    return false;
                };

                bool foundInCache = false;
                if (templateFiller->hasAiValue(settingsFileName, stepTranslation->id))
                {
                    QString cachedReply = templateFiller->getAiReply(settingsFileName, stepTranslation->id);
                    if (parseAndSetTitle(cachedReply))
                    {
                        foundInCache = true;
                    }
                }

                if (!foundInCache)
                {
                    stepTranslation->apply = [&](const QString &reply) {
                        if (parseAndSetTitle(reply))
                        {
                            templateFiller->saveAiValue(settingsFileName, stepTranslation->id, reply);
                        }
                    };
                    
                    QList<QSharedPointer<OpenAi2::StepMultipleAskAi>> steps;
                    steps.append(stepTranslation);
                    qDebug() << "--\nFillerTitle::fill translating - " + titleFrom + ":" << stepTranslation->getPrompt(0);
                    co_await OpenAi2::instance()->askGptMultipleTimeAiCoro(steps, "gpt-5.2");
                }
                
                // If succeeded (cache or AI), update SKUs
                if (!titleTranslated.isEmpty())
                {
                    const auto &skusSameTitle = titleFrom_skus[titleFrom];
                    for (const auto &curSku : skusSameTitle)
                    {
                        recordAllMarketplace(
                                    templateFiller
                                    , marketplaceTo
                                    , fieldIdTo
                                    , sku_fieldId_toValueslangCommon[curSku]
                                    , titleTranslated);
                    }
                }
            }
        }
    }
    bool isShoes = false;
    bool isClothe = false;
    bool isNoSizeConv = false;
    auto settings = templateFiller->settingsCommon();
    FillerSize::initCatBools(settings.data(), productTypeTo, isShoes, isClothe, isNoSizeConv);

    auto attributeFlagTable = templateFiller->attributeFlagsTable();
    QStringList sizeFieldIds = attributeFlagTable->getSizeFieldIds();
    // Fallback size field IDs in case Size flag was not set in attributeFlags.csv
    static const QStringList kFallbackSizeFieldIds{
        QStringLiteral("footwear_size#1.size"),
        QStringLiteral("apparel_size#1.size"),
        QStringLiteral("size#1.value"),
        QStringLiteral("size_name"),
    };
    for (const auto &fallbackId : kFallbackSizeFieldIds)
    {
        if (!sizeFieldIds.contains(fallbackId))
        {
            sizeFieldIds.append(fallbackId);
        }
    }
    for (auto it = sku_fieldId_fromValues.cbegin();
         it != sku_fieldId_fromValues.cend(); ++it)
    {
        const auto &sku = it.key();
        if (sku_fieldId_toValueslangCommon.contains(sku)
                && sku_fieldId_toValueslangCommon[sku].contains(fieldIdTo))
        {
            QString titleFromFull = it.value()[fieldIdFrom].trimmed();
            _fixTitleFormat(titleFromFull);
            const auto titleParts = TitleTranslation::splitTitle(titleFromFull);
            if (!titleParts.variation.isEmpty())
            {
                const auto &titleEnd = titleParts.variation;
                auto titleSizeParts = titleEnd.split(",");
                for (auto &titlePart : titleSizeParts)
                {
                    titlePart = titlePart.trimmed();
                }
                QString newTitle = sku_fieldId_toValueslangCommon[sku][fieldIdTo];
                QString colorPart;
                if (sku_fieldId_toValueslangCommon[sku].contains("color#1.value"))
                {
                    colorPart = sku_fieldId_toValueslangCommon[sku]["color#1.value"].trimmed();
                }
                else if (sku_fieldId_toValueslangCommon[sku].contains("color_name"))
                {
                    colorPart = sku_fieldId_toValueslangCommon[sku]["color_name"].trimmed();
                }

                QString size;
                QString sizeOrig;
                for (const auto &sizeFieldId : sizeFieldIds)
                {
                    if (size.isEmpty()
                            && sku_fieldId_toValues[sku].contains(sizeFieldId)
                            && !sku_fieldId_toValues[sku][sizeFieldId].isEmpty())
                    {
                        size = sku_fieldId_toValues[sku][sizeFieldId].trimmed();
                    }
                    if (sizeOrig.isEmpty()
                            && sku_fieldId_fromValues[sku].contains(sizeFieldId)
                            && !sku_fieldId_fromValues[sku][sizeFieldId].isEmpty())
                    {
                        sizeOrig = sku_fieldId_fromValues[sku][sizeFieldId].trimmed();
                    }
                }

                QString sizeText;
                const bool hasSourceSizePart = (titleSizeParts.size() >= 2)
                        || (titleSizeParts.size() == 1 && (colorPart.isEmpty() || !size.isEmpty() || !sizeOrig.isEmpty()));
                if (hasSourceSizePart && titleSizeParts.size() > 0)
                {
                    const QString &sizePart = titleSizeParts.last();
                    const QString sourceSizeBase = sizePart.contains("=")
                            ? sizePart.split("=")[0].trimmed()
                            : sizePart.trimmed();
                    const QString labelSize = sourceSizeBase.contains("-")
                            ? sourceSizeBase.split("-").last().trimmed()
                            : sourceSizeBase;

                    if (isNoSizeConv)
                    {
                        if (!sizeOrig.isEmpty() && !size.isEmpty() && sizeOrig != size)
                        {
                            sizeText = sizeOrig + "=" + size;
                        }
                        else if (!size.isEmpty())
                        {
                            sizeText = size;
                        }
                        else if (!sizeOrig.isEmpty())
                        {
                            sizeText = sizeOrig;
                        }
                        else
                        {
                            sizeText = sizePart;
                        }
                    }
                    else
                    {
                        if (size.isEmpty())
                        {
                            // Size was not converted/populated for target: keep source size label instead of dropping it
                            sizeText = !sizePart.isEmpty() ? sizePart : sizeOrig;
                        }
                        else if (labelSize != size)
                        {
                            // label size is e.g. 36 (or EU-36), country size is converted e.g. UK/AU-4
                            const QString sizeCountry = _get_sizeCountry(
                                    templateFiller, countryCodeTo, productTypeFrom, gender, age);
                            const QString targetSizeStr = sizeCountry.isEmpty()
                                    ? size
                                    : (sizeCountry + "-" + size);
                            const QString leftLabel = !sourceSizeBase.isEmpty() ? sourceSizeBase : labelSize;
                            sizeText = leftLabel.isEmpty() ? targetSizeStr : (leftLabel + "=" + targetSizeStr);
                        }
                        else
                        {
                            // Same size system (e.g. FR EU-33 -> AE/DE/SA 33): preserve source prefix like EU-33 if present
                            sizeText = (!sourceSizeBase.isEmpty() && sourceSizeBase.endsWith(size))
                                    ? sourceSizeBase
                                    : size;
                        }
                    }
                }

                QStringList variationParts;
                if (!colorPart.isEmpty())
                {
                    variationParts << colorPart;
                }
                if (!sizeText.isEmpty())
                {
                    variationParts << sizeText;
                }
                const QString titleToAdd = variationParts.join(", ");
                if (!titleToAdd.isEmpty())
                {
                    newTitle += " (";
                    newTitle += titleToAdd;
                    newTitle += ")";
                }
                Q_ASSERT(!newTitle.contains(", ="));
                Q_ASSERT(!newTitle.contains(", )"));
                sku_fieldId_toValues[sku][fieldIdTo] = newTitle;
            }
            else
            {
                sku_fieldId_toValues[sku][fieldIdTo] = sku_fieldId_toValueslangCommon[sku][fieldIdTo]; // Parent title without color / size informations
            }
        }
    }
     co_return;
}

void FillerTitle::_fixTitleFormat(QString &titleFull) const
{
    while (titleFull.contains("  "))
    {
        titleFull.replace("  ", " ");
    }
    if (titleFull.contains("(") && !titleFull.contains(" ("))
    {
        titleFull.replace("(", " (");
    }
}

QString FillerTitle::_get_sizeCountry(
        TemplateFiller *templateFiller
        , const QString &countryCodeTo
        , const QString &productType
        , AbstractFiller::Gender gender
        , AbstractFiller::Age age) const
{
    auto settings = templateFiller->settingsCommon();
    bool isShoes = false;
    bool isClothe = false;
    bool isNoSizeConv = false;
    FillerSize::initCatBools(settings.data(), productType, isShoes, isClothe, isNoSizeConv);

    if (isNoSizeConv)
    {
        return QString{};
    }

    // Helper lambda to determine region from a conversion table
    auto getRegion = [&](const auto &table) -> QString {
        if (table.isEmpty())
        {
            return countryCodeTo;
        }
        const auto &baseSizes = table.first();
        if (!baseSizes.contains(countryCodeTo))
        {
            return countryCodeTo;
        }

        if (baseSizes.contains("COM") && baseSizes[countryCodeTo] == baseSizes["COM"])
        {
            return "US";
        }
        if (baseSizes.contains("UK") && baseSizes[countryCodeTo] == baseSizes["UK"])
        {
            return "UK/AU";
        }
        
        // Check FR group
        if (baseSizes.contains("FR") && baseSizes[countryCodeTo] == baseSizes["FR"])
        {
            // Disambiguate if FR and DE are same (e.g. Men Clothes)
            if (baseSizes.contains("DE") && baseSizes["FR"] == baseSizes["DE"])
            {
                 // If specific country is DE-aligned in preference?
                 // Original logic roughly: TR, ES, BE -> FR. Others -> EU (DE).
                 // FR itself -> FR.
                 QSet<QString> frGroup{"FR", "BE", "ES", "TR"};
                 if (frGroup.contains(countryCodeTo))
                 {
                     return "FR";
                 }
                 return "EU";
            }
            return "FR";
        }

        // Check EU (DE) group
        if (baseSizes.contains("DE") && baseSizes[countryCodeTo] == baseSizes["DE"])
        {
            return "EU";
        }

        // Check IT
        if (baseSizes.contains("IT") && baseSizes[countryCodeTo] == baseSizes["IT"])
        {
            return "IT";
        }

        return countryCodeTo;
    };

    if (isShoes)
    {
        if (gender == AbstractFiller::Gender::Female && age == AbstractFiller::Age::Adult)
        {
             return getRegion(FillerSize::SHOE_FEMALE_ADULT_SIZES);
        }
        else if (gender == AbstractFiller::Gender::Male && age == AbstractFiller::Age::Adult)
        {
             return getRegion(FillerSize::SHOE_MALE_ADULT_SIZES);
        }
             
         // Fallback for other shoe types? Or assume EU/US mapping still holds?
         // For now, if undefined gender, defaulting to old behavior logic or trying generic maps?
         // Since we don't have generic maps, we can try Female Adult as a proxy for region mapping?
         // Or just fallback to "US"/"EU" hardcoded checks.
         // Let's fallback to manual checks if table not found.
         if (countryCodeTo == "CA" || countryCodeTo == "COM")
         {
             return "US";
         }
         if (countryCodeTo == "UK" || countryCodeTo == "AU")
         {
             return "UK/AU";
         }
         QSet<QString> euCountries{"FR", "TR", "BE", "IT", "ES", "DE", "PL", "NL", "SE", "IE", "AE", "SA"};
         if (euCountries.contains(countryCodeTo))
         {
             return "EU";
         }
    }
    else if (isClothe)
    {
         if (gender == AbstractFiller::Gender::Female && age == AbstractFiller::Age::Adult)
         {
             return getRegion(FillerSize::CLOTHE_FEMALE_ADULT_SIZES);
         }
         else if (gender == AbstractFiller::Gender::Male && age == AbstractFiller::Age::Adult)
         {
             return getRegion(FillerSize::CLOTHE_MALE_ADULT_SIZES);
         }
             
         // Fallback
         if (countryCodeTo == "CA" || countryCodeTo == "COM")
         {
             return "US";
         }
         if (countryCodeTo == "UK" || countryCodeTo == "AU")
         {
             return "UK/AU";
         }
         if (countryCodeTo == "TR"  || countryCodeTo == "ES"|| countryCodeTo == "BE")
         {
             return "FR";
         }
         QSet<QString> euCountries{"DE", "PL", "NL", "SE", "IE", "AE", "SA"};
         if (euCountries.contains(countryCodeTo))
         {
             return "EU";
         }
    }
    
    // Default fallback
    if (countryCodeTo == "CA" || countryCodeTo == "COM")
    {
        return "US";
    }
    if (countryCodeTo == "UK" || countryCodeTo == "AU")
    {
        return "UK/AU";
    }

    return countryCodeTo;
}

QHash<QString, QSet<QString>> FillerTitle::_get_titleFrom_skus(
        const QHash<QString, QHash<QString, QString>> &sku_fieldId_fromValues
        , const QString &fieldIdFrom) const
{
    QHash<QString, QSet<QString>> titleFrom_skus;
    for (auto it = sku_fieldId_fromValues.cbegin();
         it != sku_fieldId_fromValues.cend(); ++it)
    {
        const auto &sku = it.key();
        if (it.value().contains(fieldIdFrom))
        {
            QString titleFromFull = it.value()[fieldIdFrom].trimmed();
            _fixTitleFormat(titleFromFull);
            QString titleFrom = TitleTranslation::splitTitle(titleFromFull).body;
            titleFrom_skus[titleFrom].insert(sku);
        }
    }
    return titleFrom_skus;
}
