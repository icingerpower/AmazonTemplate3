#pragma GCC optimize("O1")
#include "AbstractTargetMarketplace.h"

QCoro::Task<QList<MarketOrder>> AbstractTargetMarketplace::fetchReturnRequests()
{
    co_return {};
}
