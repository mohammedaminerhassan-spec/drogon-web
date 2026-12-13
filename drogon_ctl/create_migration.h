#pragma once

#include <drogon/DrObject.h>
#include "CommandHandler.h"
using namespace drogon;

namespace drogon_ctl
{
class create_migration : public DrObject<create_migration>,
                         public CommandHandler
{
  public:
    void handleCommand(std::vector<std::string> &parameters) override;

    std::string script() override
    {
        return "scaffold a database migration (.up.sql/.down.sql files)";
    }

    std::string detail() override;

    bool isTopCommand() override
    {
        return true;
    }
};
}
