#include "extension.h"
#include "cmd.h"
#include "name_validation.h"
#include <string>
#include <vector>
#include <iostream>

int main(int argc, char *argv[])
{
    std::vector<std::string> args;
    if (argc < 2)
    {
        args = {"help"};
        exeCommand(args);
        return 0;
    }
    for (int i = 1; i < argc; ++i)
    {
        args.push_back(argv[i]);
    }
    if (args.size() > 0)
    {
        auto &arg = args[0];
        if (arg == "-h" || arg == "--help")
        {
            arg = "help";
        }
        else if (arg == "-v" || arg == "--version")
        {
            arg = "version";
        }
        else
        {
            for (auto iter = args.begin(); iter != args.end();)
            {
                auto &flag = *iter;
                if (flag == "-se" || flag == "--source-ext" ||
                    flag == "--source-extension")
                {
                    iter = args.erase(iter);
                    if (iter != args.end())
                    {
                        sourceExtension = *iter;
                        iter = args.erase(iter);
                    }
                    continue;
                }
                else if (flag == "-he" || flag == "--header-ext" ||
                         flag == "--header-extension")
                {
                    iter = args.erase(iter);
                    if (iter != args.end())
                    {
                        headerExtension = *iter;
                        iter = args.erase(iter);
                    }
                    continue;
                }
                ++iter;
            }
        }
    }

    // Extension values are appended to generated file names and CMake
    // content; reject anything that is not a plain identifier (this also
    // rejects flag-shaped values swallowed by the -se/-he parsing above,
    // e.g. '-he').
    if (!sourceExtension.empty() &&
        !drogon_ctl::name_validation::isPlainIdentifier(sourceExtension))
    {
        std::cerr << "Invalid source extension '" << sourceExtension << "'"
                  << std::endl;
        return 1;
    }
    if (!headerExtension.empty() &&
        !drogon_ctl::name_validation::isPlainIdentifier(headerExtension))
    {
        std::cerr << "Invalid header extension '" << headerExtension << "'"
                  << std::endl;
        return 1;
    }

    exeCommand(args);

    return 0;
}
