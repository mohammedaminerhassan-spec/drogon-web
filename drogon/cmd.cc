#include "cmd.h"
#include "CommandHandler.h"
#include <drogon/DrClassMap.h>
#include <algorithm>
#include <memory>
using namespace drogon;

void exeCommand(std::vector<std::string> &parameters)
{
    if (parameters.empty())
    {
        std::cout << "incomplete command!use help command to get usage!"
                  << std::endl;
        return;
    }
    std::string command = parameters[0];

    std::string handlerName = std::string("drogon_ctl::").append(command);
    std::replace(handlerName.begin(), handlerName.end(), '-', '_');

    parameters.erase(parameters.begin());
    auto obj = std::shared_ptr<DrObjectBase>(
        drogon::DrClassMap::newObject(handlerName));
    if (obj)
    {
        auto ctl = std::dynamic_pointer_cast<CommandHandler>(obj);
        if (ctl)
        {
            ctl->handleCommand(parameters);
        }
        else
        {
            std::cout << "command not found!use help command to get usage!"
                      << std::endl;
        }
    }
    else
    {
        std::cout << "command error!use help command to get usage!"
                  << std::endl;
    }
}
