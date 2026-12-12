#pragma once

#include <drogon/DrObject.h>
#include "CommandHandler.h"
using namespace drogon;

namespace drogon_ctl
{
class version : public DrObject<version>, public CommandHandler
{
  public:
    void handleCommand(std::vector<std::string> &parameters) override;

    std::string script() override
    {
        return "display version of this tool";
    }

    bool isTopCommand() override
    {
        return true;
    }

    version()
    {
    }
};
}
