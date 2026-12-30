#pragma once
#include "lixteen/library/project_binding.h"
#include <json_common.h>
class LIXTEEN_WORKBENCH_HOST;
class wxWindow;
namespace lixteen::wb::bound
{
void Inspect(LIXTEEN_WORKBENCH_HOST&,wxWindow*,const std::string&,const std::string&,const std::string&,bool);
void Register(const std::filesystem::path&,const library::LockedDevice&);
nlohmann::json Fields(const library::LockedDevice&,const std::string&);
library::ProjectUse Instance(const nlohmann::json&);
bool Confirm(wxWindow*,const std::vector<library::ReplacementImpact>&);
bool PrepareUpdates(LIXTEEN_WORKBENCH_HOST&,wxWindow*,const std::filesystem::path&,nlohmann::json&);
}
