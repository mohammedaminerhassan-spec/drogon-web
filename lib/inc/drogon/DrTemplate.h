#pragma once

#include <drogon/DrObject.h>
#include <drogon/DrTemplateBase.h>

namespace drogon
{
template <typename T>
class DrTemplate : public DrObject<T>, public DrTemplateBase
{
  protected:
    DrTemplate()
    {
    }
};

}
