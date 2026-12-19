#pragma once

#include <stdexcept>
#include <string>
#include <utility>

namespace creatorx {

// 异步读写只传递语言键，回到服务端线程再按当前语言格式化。
struct LocalizedError : std::runtime_error {
    explicit LocalizedError(char const* key, std::string value = {})
    : std::runtime_error(key), argument(std::move(value)) {}
    std::string argument;
};

// 图案解析等接口已生成面向玩家的完整提示。
struct UserError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// 仅在 catch 中调用。
std::string currentErrorMessage();

} // namespace creatorx
