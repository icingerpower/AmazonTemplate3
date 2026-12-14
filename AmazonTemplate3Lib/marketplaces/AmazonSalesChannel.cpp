#pragma GCC optimize("O1")
#include "AmazonSalesChannel.h"

#include "AmazonMarketplace.h"
#include "apis/AmazonInventoryApi.h"
#include "secrets/CredentialManager.h"
#include <QSettings>

namespace {
class AmazonSalesChannel : public AbstractSalesChannel
{
public:
    AmazonSalesChannel(const AmazonMarketplace &market, const QString &clientId,
                       const QString &secret, const QString &token, const QString &seller)
        : m_name(market.salesChannelName()),
          m_api(clientId, secret, token, seller, market.marketplaceId()) {}
    QString displayName() const override { return m_name; }
    QString lastError() const override { return m_api.lastError(); }
    QCoro::Task<void> fetchOrderCount(QDateTime from, QDateTime to, int *out) override
    {
        co_await m_api.fetchOrderCount(from, to, out);
    }
    void setReadCancellation(std::shared_ptr<bool> cancelled) override { m_api.setReadCancellation(std::move(cancelled)); }
    void setReadProgress(std::function<void(const QString &)> progress) override { m_api.setReadProgress(std::move(progress)); }
    QCoro::Task<void> fetchMonthlyOrderCounts(QList<QDate> months, QDateTime until,
                                             QList<SalesMonthCount> *out) override
    {
        QList<int> counts;
        co_await m_api.fetchMonthlyOrderCounts(months, until, &counts);
        out->clear();
        for (int count : counts)
            out->append({count, count < 0 ? m_api.lastError() : QString()});
    }
private:
    QString m_name;
    AmazonInventoryApi m_api;
};
}

QList<AbstractSalesChannel *> AmazonSalesChannelFactory::createSalesChannels(QSettings *settings) const
{
    const auto secret = [this, settings](const QString &key) {
        if (m_credentialApp.isEmpty())
            return settings->value(key).toString();
        return CredentialManager::lookup(m_credentialApp, key,
                                         settings->value(key).toString());
    };
    const auto client = secret(QStringLiteral("AmazonApi/lwaClientId"));
    const auto clientSecret = secret(QStringLiteral("AmazonApi/lwaClientSecret"));
    QList<AbstractSalesChannel *> channels;
    if (client.isEmpty() || clientSecret.isEmpty())
        return channels;
    for (const QString &region : {QStringLiteral("eu"), QStringLiteral("ae"), QStringLiteral("sa"),
                                  QStringLiteral("na"), QStringLiteral("jp")}) {
        const QString prefix = "AmazonApi/" + region + '/';
        const auto token = secret(prefix + "lwaRefreshToken");
        if (token.isEmpty())
            continue;
        const auto seller = settings->value(prefix + "sellerId").toString();
        if (region == QLatin1String("ae") || region == QLatin1String("sa")) {
            if (const auto *market = AmazonMarketplace::forCountryCode(region.toUpper()))
                channels.append(new AmazonSalesChannel(*market, client, clientSecret, token, seller));
            continue;
        }
        const auto marketRegion = region == QLatin1String("eu") ? AmazonMarketplace::Region::Europe
                                : region == QLatin1String("na") ? AmazonMarketplace::Region::NorthAmerica
                                                                : AmazonMarketplace::Region::Japan;
        for (const auto *market : AmazonMarketplace::forRegion(marketRegion))
            channels.append(new AmazonSalesChannel(*market, client, clientSecret, token, seller));
    }
    return channels;
}
