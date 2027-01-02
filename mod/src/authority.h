#pragma once
namespace authority {
void Register();   // console commands
void OnInit();     // install hooks
bool GuardEnabled();
void CloseWidgets();        // client, about to leave the map
void PruneWidgetStacks();   // forget menus that no longer exist (see authority.cpp)
}
