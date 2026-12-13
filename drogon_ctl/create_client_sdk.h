#pragma once

#include <drogon/DrObject.h>
#include "CommandHandler.h"
using namespace drogon;

namespace drogon_ctl
{
class create_client_sdk : public DrObject<create_client_sdk>,
                          public CommandHandler
{
  public:
    void handleCommand(std::vector<std::string> &parameters) override;

    std::string script() override
    {
        return "generate a client SDK from an OpenAPI, GraphQL "
               "introspection, or proto description";
    }

    bool isTopCommand() override
    {
        return true;
    }

    std::string detail() override;
};
}
