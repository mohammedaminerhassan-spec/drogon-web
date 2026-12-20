#pragma once

#include <drogon/DrObject.h>
#include "CommandHandler.h"
using namespace drogon;

namespace drogon_ctl
{
class migrate : public DrObject<migrate>, public CommandHandler
{
  public:
    void handleCommand(std::vector<std::string> &parameters) override;

    std::string script() override
    {
        return "apply or roll back database migrations (up|down|status)";
    }

    std::string detail() override;

    bool isTopCommand() override
    {
        return true;
    }
};
}
