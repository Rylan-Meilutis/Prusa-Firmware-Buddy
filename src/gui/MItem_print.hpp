/*****************************************************************************/
// print related menu items
#pragma once
#include "WindowMenuItems.hpp"
#include "i18n.h"
#include <guiconfig/guiconfig.h>
#include <option/has_indx.h>
#include <WindowItemFormatableLabel.hpp>
#include <gui/menu_item/menu_item_virtual_submenu.hpp>
#include <option/has_tool_mapping.h>

#if HAS_TOOL_MAPPING()
// Read-only during a job: changing a mapping mid-extrusion is not a safe override.
class MI_LIVE_TOOL_MAPPING : public IWindowMenuItem {
public:
    explicit MI_LIVE_TOOL_MAPPING(int logical);
    static constexpr int index(int logical) { return logical; }
    void Loop() override;

private:
    int logical_;
    int previous_ = -2;
    char label_[32] {};
};
#endif

/// Nozzle target temperature (adjustable spin)
class MI_NOZZLE_TARGET_TEMP : private NumericInputConfigHolder, public WiSpin {

public:
    MI_NOZZLE_TARGET_TEMP(std::variant<PhysicalToolIndex, CurrentlySelectedTool> tool = CurrentlySelectedTool {});

protected:
    void OnClick() override;
    void Loop() override;

private:
    const std::variant<PhysicalToolIndex, CurrentlySelectedTool> tool_;

    /// Resolved tool that is updated in Loop(). Cached so that a tool change mid-edit doesn't write to a wrong tool.
    std::optional<PhysicalToolIndex> resolved_tool_;

    StringViewUtf8Parameters<4> label_params_;
};

/// Nozzle current temperature (read only, auto updating)
class MI_INFO_NOZZLE_TEMP : public MenuItemAutoUpdatingLabel<float> {
public:
    MI_INFO_NOZZLE_TEMP(std::variant<PhysicalToolIndex, CurrentlySelectedTool> tool = CurrentlySelectedTool {});

    float value() const;

private:
    StringViewUtf8Parameters<4> label_params_;
    const std::variant<PhysicalToolIndex, CurrentlySelectedTool> tool_;
};

#if HAS_TEMP_HEATBREAK
/// Heatbreak current temperature (read only, auto updating)
class MI_INFO_HEATBREAK_TEMP : public MenuItemAutoUpdatingLabel<float> {
public:
    MI_INFO_HEATBREAK_TEMP(std::variant<PhysicalToolIndex, CurrentlySelectedTool> tool = CurrentlySelectedTool {});

    float value() const;

private:
    StringViewUtf8Parameters<4> label_params_;
    const std::variant<PhysicalToolIndex, CurrentlySelectedTool> tool_;
};
#endif

class MI_HEATBED : public WiSpin {
    constexpr static const char *label =
#if HAS_MINI_DISPLAY()
        N_("Heatbed");
#else
        N_("Heatbed Temperature");
#endif

public:
    MI_HEATBED();
    virtual void OnClick() override;
    virtual void Loop() override;
};

class MI_PRINTFAN : public WiSpin {
    constexpr static const char *label =
#if HAS_MINI_DISPLAY()
        N_("Print Fan");
#else
        N_("Print Fan Speed");
#endif

public:
    MI_PRINTFAN();
    virtual void OnClick() override;
    virtual void Loop() override;
};

#if HAS_INDX()
class MI_DOCKFAN : public WiSpin {
    constexpr static const char *label = N_("Dock Fan");

public:
    MI_DOCKFAN();
    virtual void OnClick() override;
    virtual void Loop() override;
};
#endif

class MI_SPEED : public WiSpin {
    constexpr static const char *label = N_("Print Speed");

public:
    MI_SPEED();
    virtual void OnClick() override;
    virtual void Loop() override;
};

/// Flow factor (adjustable spin)
class MI_FLOW_FACTOR : public WiSpin {

public:
    MI_FLOW_FACTOR(std::variant<VirtualToolIndex, CurrentlySelectedTool> tool = CurrentlySelectedTool {});

protected:
    void OnClick() override;
    void Loop() override;

private:
    const std::variant<VirtualToolIndex, CurrentlySelectedTool> tool_;

    /// Resolved tool that is updated in Loop(). Cached so that a tool change mid-edit doesn't write to a wrong tool.
    std::optional<VirtualToolIndex> resolved_tool_;

    StringViewUtf8Parameters<4> label_params_;
};

using MI_FLOW_FACTORS = MenuItemVirtualSubmenu<N_("Flow Factors"), MI_FLOW_FACTOR, VirtualToolIndex::count, VirtualToolIndex::from_raw>;
