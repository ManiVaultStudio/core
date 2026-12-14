// SPDX-License-Identifier: LGPL-3.0-or-later
// A corresponding LICENSE file is located in the root directory of this source tree
// Copyright (C) 2023 BioVault (Biomedical Visual Analytics Unit LUMC - TU Delft)

#include "DeveloperSettingsAction.h"

#include <Application.h>
#include <CoreInterface.h>

#include <util/StyledIcon.h>

namespace mv::gui
{

DeveloperSettingsAction::DeveloperSettingsAction(QObject* parent) :
    GlobalSettingsGroupAction(parent, "Developer"),
    _enableDeveloperAddonsAction(this, "Enable developer add-ons", false)
{
    setIconByName("code");

    _enableDeveloperAddonsAction.setToolTip("Developer menus and controls update immediately. Developer-only plugins are loaded or excluded after restarting ManiVault Studio.");
    _enableDeveloperAddonsAction.setDescription(
        "<p>Turning this on immediately shows developer menus and controls in plugins that are already loaded. Plugins marked for developer use are loaded only at startup, so restart ManiVault Studio to make those plugins available.</p>"
        "<p>Turning this off immediately hides developer menus and controls. Developer-only plugins that are already loaded remain available until restart, then are excluded from the next launch.</p>");
    addAction(&_enableDeveloperAddonsAction);

    const auto legacyDeveloperMenuSetting = QStringLiteral("DeveloperMenu/Visible");
    const auto newSettingPath = _enableDeveloperAddonsAction.getSettingsPrefix();

    if (!Application::current()->hasSetting(newSettingPath) && Application::current()->hasSetting(legacyDeveloperMenuSetting))
        _enableDeveloperAddonsAction.setChecked(Application::current()->getSetting(legacyDeveloperMenuSetting).toBool());

    connect(&_enableDeveloperAddonsAction, &ToggleAction::toggled, this, [this](bool enabled) {
        const auto title = QStringLiteral("Restart required");
        const auto description = enabled
            ? QStringLiteral("Developer menus and controls update immediately. Developer-only plugins will be available after restarting ManiVault Studio.")
            : QStringLiteral("Developer menus and controls update immediately. Currently loaded developer-only plugins remain available until restart and will be excluded from the next launch.");

        mv::help().addNotification(title, description, util::StyledIcon("code"));
    });
}

ToggleAction& DeveloperSettingsAction::getEnableDeveloperAddonsAction()
{
    return _enableDeveloperAddonsAction;
}

bool DeveloperSettingsAction::isDeveloperAddonsEnabled() const
{
    return _enableDeveloperAddonsAction.isChecked();
}

}
