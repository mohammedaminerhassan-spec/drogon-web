#include "help.h"
#include "extension.h"
#include <drogon/DrClassMap.h>
#include <algorithm>
#include <iostream>
#include <memory>
using namespace drogon_ctl;

void help::handleCommand(std::vector<std::string> &parameters)
{
    if (parameters.size() == 0)
    {
        std::cout << "usage: drogon_ctl [-v | --version] [-h | --help] "
                     "<command> [<args>]"
                  << std::endl;
        std::cout << "Global Options:" << std::endl;
        std::cout << "  -se, --source-ext, --source-extension <ext>  Specify "
                     "output source file extension (default: "
                  << sourceExtension << ")" << std::endl;
        std::cout << "  -he, --header-ext, --header-extension <ext>  Specify "
                     "output header file extension (default: "
                  << headerExtension << ")" << std::endl;
        std::cout << "commands list:" << std::endl;
        for (auto &className : drogon::DrClassMap::getAllClassName())
        {
            auto classPtr = std::shared_ptr<DrObjectBase>(
                drogon::DrClassMap::newObject(className));
            if (classPtr)
            {
                auto cmdHdlPtr =
                    std::dynamic_pointer_cast<CommandHandler>(classPtr);
                if (cmdHdlPtr)
                {
                    if (!cmdHdlPtr->isTopCommand())
                        continue;
                    auto pos = className.rfind("::");
                    if (pos != std::string::npos)
                    {
                        className = className.substr(pos + 2);
                    }
                    // Top-level commands are invoked with hyphens
                    // (create-client-sdk); cmd.cc maps '-' back to '_' for
                    // class lookup, so print the hyphenated spelling the
                    // usage strings use.
                    for (auto &ch : className)
                    {
                        if (ch == '_')
                            ch = '-';
                    }
                    while (className.length() < 24)
                        className.append(" ");
                    std::cout << className << cmdHdlPtr->script() << std::endl;
                }
            }
        }
    }
    else
    {
        auto cmd = std::string("drogon_ctl::") + parameters[0];
        std::replace(cmd.begin(), cmd.end(), '-', '_');

        auto classPtr =
            std::shared_ptr<DrObjectBase>(drogon::DrClassMap::newObject(cmd));
        if (classPtr)
        {
            auto cmdHdlPtr =
                std::dynamic_pointer_cast<CommandHandler>(classPtr);
            if (cmdHdlPtr)
            {
                if (cmdHdlPtr->isTopCommand())
                    std::cout << cmdHdlPtr->detail() << std::endl;
            }
        }
    }
}
template class drogon::DrObject<drogon_ctl::help>;
