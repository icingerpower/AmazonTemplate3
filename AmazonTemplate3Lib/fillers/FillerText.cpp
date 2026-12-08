#include "../../common/openai/OpenAi2.h"
#include "../../common/openai/ExceptionOpenAiError.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>

#include "Attribute.h"
#include "TemplateFiller.h"
#include "AttributeFlagsTable.h"

#include "FillerText.h"
#include "AiFailureTable.h"

#include "FillerCopy.h"
#include "FillerPrice.h"
#include "FillerSize.h"
#include "FillerSelectable.h"
#include "FillerBulletPoints.h"
#include "FillerTitle.h"
#include "FillerKeywords.h"

bool FillerText::canFill(
        const TemplateFiller *templateFiller
        , const Attribute *attribute
        , const QString &marketplaceFrom
        , const QString &fieldIdFrom) const
{
    QList<const AbstractFiller *> otherFillers;
    const FillerCopy fillerCopy;
    otherFillers << &fillerCopy;
    const FillerPrice fillerPrice;
    otherFillers << &fillerPrice;
    const FillerSize fillerSize;
    otherFillers << &fillerSize;
    const FillerBulletPoints fillerBulletPoints;
    otherFillers << &fillerBulletPoints;
    const FillerSelectable fillerSelectable;
    otherFillers << &fillerSelectable;
    const FillerTitle fillerTitle;
    otherFillers << &fillerTitle;
    const FillerKeywords fillerKeywords;
    otherFillers << &fillerKeywords;
    for (const auto &filler : otherFillers)
    {
        if (filler->canFill(templateFiller,
                            attribute,
                            marketplaceFrom,
                            fieldIdFrom))
        {
            return false;
        }
    }
    return true;
}

const QHash<QString, int> FillerText::FIELD_ID_MAX_CHAR
{
    {"color#1.value", 40}
    , {"item_type_name#1.value", 40}
    , {"fabric_type#1.value", 100}
    , {"product_description#1.value", 2000}
    , {"product_description", 2000}
};

namespace {
bool hasValidDescriptionHtml(const QString &valFormatted)
{
    static const QSet<QString> allowedTags = {
        "p", "/p",
        "br", "br/",
        "b", "/b",
        "ul", "/ul",
        "li", "/li"
    };

    static const QRegularExpression tagRe(R"(<\s*([^>]+)\s*>)");
    auto it = tagRe.globalMatch(valFormatted);
    while (it.hasNext())
    {
        const auto m = it.next();
        QString inside = m.captured(1).trimmed();

        if (inside.isEmpty())
        {
            return false;
        }
        if (inside.startsWith("!--") || inside.startsWith("!") || inside.startsWith("?"))
        {
            return false;
        }

        inside = inside.toLower();
        static const QRegularExpression reg(R"(\s+)");
        inside.replace(reg, " ");

        const QString firstToken = inside.section(' ', 0, 0);
        QString tagToken = firstToken;

        if (firstToken == "br" && inside.contains(" /"))
        {
            if (inside != "br /")
            {
                return false;
            }
            tagToken = "br/";
        }
        else if (firstToken == "br/")
        {
            // ok
        }
        else if (inside.contains(' '))
        {
            return false;
        }

        if (!allowedTags.contains(tagToken))
        {
            return false;
        }
    }
    return true;
}

QString extractOversizedValidDescription(const QString &fieldIdTo, const QString &reply)
{
    if (!fieldIdTo.contains("description", Qt::CaseInsensitive)
            || !FillerText::FIELD_ID_MAX_CHAR.contains(fieldIdTo))
    {
        return {};
    }
    QJsonParseError error;
    const auto json = QJsonDocument::fromJson(reply.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError || !json.isObject())
    {
        return {};
    }
    const auto obj = json.object();
    if (!obj.contains("value") || !obj["value"].isString())
    {
        return {};
    }
    const QString val = obj["value"].toString().trimmed();
    if (val.size() <= FillerText::FIELD_ID_MAX_CHAR[fieldIdTo])
    {
        return {};
    }
    if (!hasValidDescriptionHtml(val))
    {
        return {};
    }
    return val;
}

QString buildShortenDescriptionPrompt(
        const QString &langCodeTo
        , const QString &productTypeTo
        , const QString &fieldIdTo
        , const QString &oversizedText
        , int maxChars)
{
    const int targetChars = qMax(200, maxChars - 150);
    return QString(
               "The following Amazon product description in language '%1' (Product Type: %2, Field: %3) "
               "is %4 characters long, which exceeds Amazon's hard limit of %5 characters.\n"
               "Shorten it to strictly under %6 characters (and never more than %5 characters) while "
               "keeping the same language, tone, and all key verifiable product facts.\n"
               "Simple HTML is allowed ONLY with these tags: <p>, <br>, <b>, <ul>, <li>. "
               "Do NOT use any other tags or any HTML attributes (no class/style/id, no inline CSS).\n"
               "Description to shorten:\n\"%7\"\n"
               "Output ONLY a JSON object with the key \"value\" containing the shortened HTML description.")
            .arg(langCodeTo,
                 productTypeTo,
                 fieldIdTo,
                 QString::number(oversizedText.size()),
                 QString::number(maxChars),
                 QString::number(targetChars),
                 oversizedText);
}

QString buildRetryValidationReminder(const QString &fieldIdTo, bool forbidParentheses)
{
    QString reminder = "\nIMPORTANT: Your previous reply failed validation. Reply ONLY with a valid JSON object {\"value\": \"...\"} containing a non-empty string";
    if (FillerText::FIELD_ID_MAX_CHAR.contains(fieldIdTo))
    {
        reminder += QString(", strictly at most %1 characters").arg(FillerText::FIELD_ID_MAX_CHAR[fieldIdTo]);
    }
    if (fieldIdTo.contains("description", Qt::CaseInsensitive))
    {
        reminder += ", using ONLY allowed HTML tags (<p>, <br>, <b>, <ul>, <li>) with no HTML attributes";
    }
    else
    {
        reminder += ", with NO '<' or '>' characters";
        if (forbidParentheses || fieldIdTo.contains("color", Qt::CaseInsensitive))
        {
            reminder += ", and strictly NO parentheses '(' ')' or full-width '（' '）'";
        }
    }
    reminder += ".";
    return reminder;
}
} // namespace

bool FillerText::parseAndValidate(const QString &fieldIdTo, const QString &reply, QString &valFormatted)
{
    QJsonParseError error;
    auto json = QJsonDocument::fromJson(reply.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError)
    {
        return false;
    }
    if (!json.isObject())
    {
        return false;
    }
    auto obj = json.object();
    if (!obj.contains("value") || !obj["value"].isString())
    {
        return false;
    }
    valFormatted = obj["value"].toString().trimmed();
    if (FIELD_ID_MAX_CHAR.contains(fieldIdTo)
            && valFormatted.size() > FIELD_ID_MAX_CHAR[fieldIdTo])
    {
        return false;
    }
    if (valFormatted.isEmpty())
    {
        return false;
    }
    valFormatted[0] = valFormatted[0].toUpper();
    if (fieldIdTo.contains("description", Qt::CaseInsensitive))
    {
        if (!hasValidDescriptionHtml(valFormatted))
        {
            return false;
        }
    }
    else
    {
        if (valFormatted.contains('<') || valFormatted.contains('>'))
        {
            return false;
        }
        if (fieldIdTo.contains("color", Qt::CaseInsensitive))
        {
            if (valFormatted.contains('(')
                    || valFormatted.contains(')')
                    || valFormatted.contains(QChar(0xFF08))
                    || valFormatted.contains(QChar(0xFF09)))
            {
                return false;
            }
        }
    }
    return true;
}

std::function<bool (const QString &, QString &)> FillerText::_makeParseAndValidate(const QString &fieldIdTo) const
{
    return [fieldIdTo](const QString &reply, QString &valFormatted) -> bool
    {
        return FillerText::parseAndValidate(fieldIdTo, reply, valFormatted);
    };
}

void FillerText::_saveGptReplies(
        TemplateFiller *templateFiller, const QString &settingsFileName, const QHash<QString, QString> &fieldId_gptReplies) const
{
    templateFiller->saveAiValue(settingsFileName, fieldId_gptReplies);
}

QCoro::Task<void> FillerText::fill(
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
    if (langCodeFrom == langCodeTo)
    {
        for (auto it = sku_fieldId_fromValues.cbegin();
             it != sku_fieldId_fromValues.cend(); ++it)
        {
            const auto &sku = it.key();
            const auto &fieldId_fromValues = it.value();
            if (fieldId_fromValues.contains(fieldIdFrom) && !fieldId_fromValues[fieldIdFrom].isEmpty())
            {
                const auto &curValue = it.value()[fieldIdFrom];
                if (!FIELD_ID_MAX_CHAR.contains(fieldIdTo)
                        || curValue.size() <= FIELD_ID_MAX_CHAR[fieldIdTo])
                {
                    sku_fieldId_toValues[sku][fieldIdTo] = curValue;
                    recordAllMarketplace(
                                templateFiller, marketplaceTo, fieldIdTo, sku_fieldId_toValueslangCommon[sku], curValue);
                }
            }
        }
    }

    const QString settingsFileName{"filledTexts.ini"};
    auto attributeFlagsTable = templateFiller->attributeFlagsTable();
    bool childSameValue = attributeFlagsTable->hasFlag(marketplaceFrom, fieldIdFrom, Attribute::ChildSameValue);
    bool allSameValue = attributeFlagsTable->hasFlag(marketplaceFrom, fieldIdFrom, Attribute::SameValue);
    bool childOnly = attributeFlagsTable->hasFlag(marketplaceFrom, fieldIdFrom, Attribute::ChildOnly);
    QHash<QString, QString> sku_parentSku;
    QHash<QString, QString> sku_variation;
    FillerSelectable::fillVariationsParents(parentSku_variation_skus, sku_parentSku, sku_variation);

    QList<QSharedPointer<QCoro::Task<void>>> tasks;
    
    // Group SKUs by valueId
    QHash<QString, QList<QString>> valueId_skus;
    QHash<QString, QMap<QString, QString>> valueId_valuesForAi;
    QHash<QString, QString> valueId_valueFrom;
    
    auto parseAndValidate = _makeParseAndValidate(fieldIdTo);
    QHash<QString, QString> fieldId_gptReplies;

    //QHash<QString, QString> loaded_valid_values;
    //static QSet<QString> allValueIds;
    QSet<QString> launchedValueIds;

    auto getVariationForValueId = [&](const QString &sku, bool isParent) -> QString
    {
        if (isParent)
        {
            if (allSameValue)
            {
                return *parentSku_variation_skus[sku].begin().value().begin(); // We take the first child sku
            }
        }
        else
        {
            return sku_variation[sku];
        }
        return QString();
    };

    for (auto it = sku_fieldId_fromValues.cbegin();
         it != sku_fieldId_fromValues.cend(); ++it)
    {
        const auto &sku = it.key();

        bool isParent = parentSku_variation_skus.contains(sku);
        if (!isParent || !childOnly)
        {
            if (sku_fieldId_toValueslangCommon.contains(sku)
                    && sku_fieldId_toValueslangCommon[sku].contains(fieldIdTo)
                    && !sku_fieldId_toValueslangCommon[sku][fieldIdTo].isEmpty())
            {
                sku_fieldId_toValues[sku][fieldIdTo] = sku_fieldId_toValueslangCommon[sku][fieldIdTo];
            }
            else
            {

                QString variationForValueId = getVariationForValueId(sku, isParent);

                const QString valueId = getValueId(
                            marketplaceTo
                            , countryCodeTo
                            , langCodeTo
                            , allSameValue
                            , childSameValue
                            , isParent ? sku : sku_parentSku[sku]
                                         , variationForValueId
                            , fieldIdTo
                            );
                if (launchedValueIds.contains(valueId))
                {
                    continue;
                }

                const QString cachedReply = templateFiller->findAiReplyForLanguage(
                            settingsFileName, valueId, marketplaceTo, countryCodeTo, langCodeTo);
                bool validAiValue = false;
                QString oversizedDescriptionSeed;
                if (!cachedReply.isEmpty())
                {
                    QString val;
                    validAiValue = parseAndValidate(cachedReply, val);
                    if (!validAiValue)
                    {
                        oversizedDescriptionSeed = extractOversizedValidDescription(fieldIdTo, cachedReply);
                    }
                }

                if (!validAiValue)
                {
                    launchedValueIds.insert(valueId);
                    QString valueFrom;
                    if (sku_fieldId_fromValues.contains(sku)
                            && sku_fieldId_fromValues[sku].contains(fieldIdFrom)
                            && !sku_fieldId_fromValues[sku][fieldIdFrom].isEmpty())
                    {
                        valueFrom = sku_fieldId_fromValues[sku][fieldIdFrom];
                    }
                    if (oversizedDescriptionSeed.isEmpty()
                            && langCodeFrom == langCodeTo
                            && fieldIdTo.contains("description", Qt::CaseInsensitive)
                            && FIELD_ID_MAX_CHAR.contains(fieldIdTo)
                            && valueFrom.size() > FIELD_ID_MAX_CHAR[fieldIdTo])
                    {
                        oversizedDescriptionSeed = valueFrom;
                    }

                    QMap<QString, QString> valuesForAi = sku_attribute_valuesForAi[sku];

                    auto task = [=, &fieldId_gptReplies]() -> QCoro::Task<void>
                    {
                        // Copy loop-scoped captures into coroutine-frame-local variables
                        // before any co_await to avoid GCC coroutine capture aliasing.
                        const QString vid = valueId;
                        const QString valFrom = valueFrom;
                        const QMap<QString, QString> valsForAi = valuesForAi;
                        auto lastOversizedDesc = QSharedPointer<QString>::create(oversizedDescriptionSeed);
                        const int descMaxChars = FIELD_ID_MAX_CHAR.value(fieldIdTo, 2000);

                        const auto apply = [vid, &fieldId_gptReplies](const QString &reply, const QString &valFormatted)
                        {
                            Q_UNUSED(valFormatted)
                            fieldId_gptReplies[vid] = reply;
                        };

                        QList<QSharedPointer<OpenAi2::StepMultipleAsk>> steps;

                        if (!valFrom.isEmpty() && lastOversizedDesc->isEmpty())
                        {
                            QString prompt = "Translate the following text from " + langCodeFrom + " to "
                                    + langCodeTo + ".\n"
                                    "Product Type: "
                                    + productTypeTo + "\n"
                                    "Field ID: "
                                    + fieldIdTo + "\n"
                                    "Text to translate: \""
                                    + valFrom + "\"\n";
                            if (FIELD_ID_MAX_CHAR.contains(fieldIdTo))
                            {
                                prompt += "Keep the translated text under "
                                        + QString::number(FIELD_ID_MAX_CHAR[fieldIdTo])
                                        + " characters.\n";
                            }
                            if (fieldIdTo.contains("description", Qt::CaseInsensitive))
                            {
                                prompt += "Simple HTML is allowed ONLY with these tags: <p>, <br>, <b>, <ul>, <li>. "
                                          "Do NOT use any other tags or any HTML attributes.\n";
                            }
                            else
                            {
                                prompt += "Do NOT use any HTML tags or '<' / '>' characters.\n";
                                if (fieldIdTo.contains("color", Qt::CaseInsensitive))
                                {
                                    prompt += "Do NOT use parentheses '(' or ')' (or full-width '（' or '）') anywhere in the translated color name; express nuances without parenthetical clarifications.\n";
                                }
                            }
                            prompt += "Output ONLY a JSON object with the key \"value\" containing the translated text.";
                            auto step = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
                            const bool isDescTranslation = fieldIdTo.contains("description", Qt::CaseInsensitive);
                            step->complexity = isDescTranslation ? OpenAi2::Complexity::Hard : OpenAi2::Complexity::Simple;
                            qDebug() << "\n--\nFillerText getPrompt WITH valueFrom:" << prompt;
                            step->getPrompt = [prompt, fieldIdTo, langCodeTo, productTypeTo, lastOversizedDesc, descMaxChars](int attempt) {
                                if (!lastOversizedDesc->isEmpty())
                                {
                                    QString shortenPrompt = buildShortenDescriptionPrompt(
                                                langCodeTo, productTypeTo, fieldIdTo, *lastOversizedDesc, descMaxChars);
                                    if (attempt > 0)
                                    {
                                        shortenPrompt += buildRetryValidationReminder(fieldIdTo, false);
                                    }
                                    return shortenPrompt;
                                }
                                if (attempt <= 0)
                                {
                                    return prompt;
                                }
                                return prompt + buildRetryValidationReminder(fieldIdTo, false);
                            };
                            step->maxRetries = 5;
                            step->neededReplies = 1;
                            step->validate = [parseAndValidate, fieldIdTo, lastOversizedDesc](const QString &reply, const QString &)
                            {
                                QString val;
                                if (parseAndValidate(reply, val))
                                {
                                    return true;
                                }
                                const QString oversized = extractOversizedValidDescription(fieldIdTo, reply);
                                if (!oversized.isEmpty())
                                {
                                    *lastOversizedDesc = oversized;
                                }
                                return false;
                            };
                            step->chooseBest = [](const QList<QString> &replies) -> QString
                            {
                                return replies.isEmpty() ? QString() : replies.first();
                            };
                            step->apply = [parseAndValidate, apply](const QString &reply)
                            {
                                QString valFormatted;
                                if (parseAndValidate(reply, valFormatted))
                                {
                                    apply(reply, valFormatted);
                                }
                            };
                            step->onLastError = [templateFiller, marketplaceTo, countryCodeTo, countryCodeFrom, fieldIdTo](
                                    const QString &reply, QNetworkReply::NetworkError networkError, const QString &lastWhy) -> bool
                            {
                                QString errorMsg = QString("NetworkError: %1 | Reply: %2 | Error: %3")
                                        .arg(QString::number(networkError), reply, lastWhy);
                                templateFiller->aiFailureTable()->recordError(marketplaceTo, countryCodeTo, countryCodeFrom, fieldIdTo, errorMsg);
                                return true;
                            };
                            steps << step;
                        }
                        else
                        {
                            auto step = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
                            QString prompt;
                            bool isDescription = fieldIdTo.contains("product_description", Qt::CaseInsensitive);
                            prompt += "Lang: " + langCodeTo + ". Product Type: " + productTypeTo + ". Field: " + fieldIdTo + "\n";
                            prompt += "Attributes: ";
                            for (auto itAttr = valsForAi.begin(); itAttr != valsForAi.end(); ++itAttr)
                            {
                                prompt += itAttr.key() + ": " + itAttr.value() + ", ";
                            }
                            prompt += "\n";

                            if (isDescription)
                            {
                                prompt += "Write a description that increases perceived value while respecting Amazon policies, strictly under 1800 characters. "
                                        "Do not invent information; only state verifiable facts. Simple HTML allowed ONLY with these tags: "
                                        "<p>, <br>, <b>, <ul>, <li>. "
                                        "Do NOT use any other tags or any HTML attributes (no class/style/id, no inline CSS). "
                                        "Answer important buyer questions (compatibility, dimensions, materials, what’s included, usage/care, warranty if provided).";
                            }
                            else
                            {
                                if (FIELD_ID_MAX_CHAR.contains(fieldIdTo))
                                {
                                    prompt += "Write a short set of words for this field. Under " + QString::number(FIELD_ID_MAX_CHAR[fieldIdTo]) + " characters.";
                                }
                                else
                                {
                                    prompt += "Write a short text for this field.";
                                }
                                prompt += " Do NOT use parentheses or '<' / '>' characters.";
                            }
                            prompt += "\nOutput ONLY a JSON object with the key \"value\" containing the generated text.";

                            qDebug() << "\n--\nFillerText getPrompt NO valueFrom:" << prompt;
                            step->getPrompt = [prompt, fieldIdTo, isDescription, langCodeTo, productTypeTo, lastOversizedDesc, descMaxChars](int attempt) {
                                if (!lastOversizedDesc->isEmpty())
                                {
                                    QString shortenPrompt = buildShortenDescriptionPrompt(
                                                langCodeTo, productTypeTo, fieldIdTo, *lastOversizedDesc, descMaxChars);
                                    if (attempt > 0)
                                    {
                                        shortenPrompt += buildRetryValidationReminder(fieldIdTo, false);
                                    }
                                    return shortenPrompt;
                                }
                                if (attempt <= 0)
                                {
                                    return prompt;
                                }
                                return prompt + buildRetryValidationReminder(fieldIdTo, !isDescription);
                            };
                            step->maxRetries = isDescription ? 8 : 5;
                            // In CLI mode (already routed to Hard CLI for descriptions), 1 validated
                            // reply avoids doubling generation latency while OpenAI API keeps 2.
                            // Shortening an already-drafted oversized description also only needs 1 reply.
                            step->neededReplies = (!lastOversizedDesc->isEmpty() || OpenAi2::instance()->hasCustomTransport()) ? 1 : 2;
                            step->complexity = isDescription ? OpenAi2::Complexity::Hard : OpenAi2::Complexity::Simple;
                            step->validate = [parseAndValidate, fieldIdTo, lastOversizedDesc](const QString &reply, const QString &)
                            {
                                QString val;
                                if (parseAndValidate(reply, val))
                                {
                                    return true;
                                }
                                const QString oversized = extractOversizedValidDescription(fieldIdTo, reply);
                                if (!oversized.isEmpty())
                                {
                                    *lastOversizedDesc = oversized;
                                }
                                return false;
                            };
                            step->chooseBest = [isDescription](const QStringList &replies) -> QString
                            {
                                QString bestReply;
                                if (replies.isEmpty())
                                {
                                    return bestReply;
                                }
                                int bestLen = -1;
                                for (const auto &reply : replies)
                                {
                                    QJsonParseError error;
                                    auto doc = QJsonDocument::fromJson(reply.toUtf8(), &error);
                                    if (error.error == QJsonParseError::NoError && doc.isObject())
                                    {
                                        QString val = doc.object()["value"].toString();
                                        int len = val.length();
                                        if (isDescription)
                                        {
                                            if (len < 1900 && len > bestLen)
                                            {
                                                bestLen = len;
                                                bestReply = reply;
                                            }
                                        }
                                        else
                                        {
                                            // Pick smallest
                                            if (bestLen == -1 || len < bestLen)
                                            {
                                                bestLen = len;
                                                bestReply = reply;
                                            }
                                        }
                                    }
                                }
                                // Fallback if no specific criteria met (e.g. all > 1900), just return first valid
                                if (bestReply.isEmpty() && !replies.isEmpty())
                                {
                                    return replies.first();
                                }
                                return bestReply;
                            };
                            step->apply = [parseAndValidate, apply](const QString &reply) {
                                QString valFormatted;
                                if (parseAndValidate(reply, valFormatted))
                                {
                                    apply(reply, valFormatted);
                                }
                            };
                            step->onLastError = [templateFiller, marketplaceTo, countryCodeTo, countryCodeFrom, fieldIdTo](const QString &reply, QNetworkReply::NetworkError networkError, const QString &lastWhy) -> bool
                            {
                                QString errorMsg = QString("NetworkError: %1 | Reply: %2 | Error: %3")
                                        .arg(QString::number(networkError), reply, lastWhy);
                                templateFiller->aiFailureTable()->recordError(marketplaceTo, countryCodeTo, countryCodeFrom, fieldIdTo, errorMsg);
                                return true;
                            };
                            steps << step;
                        }
                        try {
                            co_await OpenAi2::instance()->askGptMultipleTimeCoro(steps, "gpt-5.2");
                        } catch (const ExceptionOpenAiError &e) {
                            qWarning() << "FillerText::fill AI step failed for" << fieldIdTo << vid << ":" << e.error();
                        }
                    };
                    tasks << QSharedPointer<QCoro::Task<void>>::create(task());
                }

            }

        }
    }
    for (const auto &task : tasks)
    {
        co_await *task;
    }
    _saveGptReplies(templateFiller, settingsFileName, fieldId_gptReplies);
    for (auto it = sku_fieldId_fromValues.cbegin();
         it != sku_fieldId_fromValues.cend(); ++it)
    {
        const auto &sku = it.key();

        bool isParent = parentSku_variation_skus.contains(sku);
        if (!isParent || !childOnly)
        {
            if (!sku_fieldId_toValues.contains(sku)
                    || !sku_fieldId_toValues[sku].contains(fieldIdTo)
                    || sku_fieldId_toValues[sku][fieldIdTo].isEmpty())
            {
                QString variationForValueId = getVariationForValueId(sku, isParent);
                const QString &valueId = getValueId(
                            marketplaceTo
                            , countryCodeTo
                            , langCodeTo
                            , allSameValue
                            , childSameValue
                            , isParent ? sku : sku_parentSku[sku]
                                         , variationForValueId
                            , fieldIdTo
                            );
                const QString reply = templateFiller->findAiReplyForLanguage(
                            settingsFileName, valueId, marketplaceTo, countryCodeTo, langCodeTo);
                if (!reply.isEmpty())
                {
                    QString valFormatted;
                    if (parseAndValidate(reply, valFormatted))
                    {
                        sku_fieldId_toValues[sku][fieldIdTo] = valFormatted;
                        recordAllMarketplace(
                                    templateFiller, marketplaceTo, fieldIdTo, sku_fieldId_toValueslangCommon[sku], valFormatted);
                        sku_fieldId_toValues[sku][fieldIdTo] = valFormatted;
                    }
                }
                else
                {
                    qDebug() << "--\nFillerText::fill FAILURE - no templateFiller->hasAiValue :" << sku << valueId;
                }
            }
        }
    }



    co_return;
}
