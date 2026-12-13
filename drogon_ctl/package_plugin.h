#pragma once

#include <drogon/DrObject.h>
#include "CommandHandler.h"
using namespace drogon;

namespace drogon_ctl
{
class package_plugin : public DrObject<package_plugin>, public CommandHandler
{
  public:
    void handleCommand(std::vector<std::string> &parameters) override;

    std::string script() override
    {
        return "validate a plugin directory and write a dist package "
               "with SHA-256 checksums";
    }

    bool isTopCommand() override
    {
        return true;
    }

    std::string detail() override;
};
}
