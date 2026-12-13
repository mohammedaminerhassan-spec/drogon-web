#pragma once

#include <drogon/DrObject.h>
#include "CommandHandler.h"
using namespace drogon;

namespace drogon_ctl
{
class install_plugin : public DrObject<install_plugin>, public CommandHandler
{
  public:
    void handleCommand(std::vector<std::string> &parameters) override;

    std::string script() override
    {
        return "install a packaged plugin into a prefix lib directory";
    }

    bool isTopCommand() override
    {
        return true;
    }

    std::string detail() override;
};
}
