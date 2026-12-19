#pragma once

#include "ll/api/ui/form/CustomForm.h"
#include "mc/platform/UUID.h"

#include <functional>
#include <memory>
#include <string>

namespace creatorx::ui {

// 将提交操作延迟到 DDUI 关闭后，避免和下一张表单或大操作确认窗口冲突。
struct EditForm : std::enable_shared_from_this<EditForm> {
    using Action = std::function<void(Player&)>;

    mce::UUID uuid;
    ll::ui::CustomForm form;
    bool finished{};

    EditForm(Player& player, std::string title);
    void blockSearch(
        Player& player, std::function<void(std::string const&)> picked,
        ll::ui::ObservableBoolean visible = ll::ui::ObservableBoolean(true)
    );
    void submitButton(std::string label);
    void submit();
    void show(Action submitted, Action cancelled = {});

private:
    Action onSubmit;
    Action onCancel;
};

} // namespace creatorx::ui
