#include "HttpResponseImpl.h"
#include <drogon/LocalHostFilter.h>
using namespace drogon;

void LocalHostFilter::doFilter(const HttpRequestPtr &req,
                               FilterCallback &&fcb,
                               FilterChainCallback &&fccb)
{
    if (req->peerAddr().isLoopbackIp())
    {
        fccb();
        return;
    }
    auto res = drogon::HttpResponse::newNotFoundResponse(req);
    fcb(res);
}
