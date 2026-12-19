#include "I18n/Errors.h"
#include "mod/Global.h"
#include <system_error>

namespace creatorx {

std::string currentErrorMessage() {
    try {
        throw;
    } catch (LocalizedError const& error) {
        return tr(error.what(), error.argument);
    } catch (UserError const& error) {
        return error.what();
    } catch (std::system_error const& error) {
        logger.error(tr("advanced.failed", error.what()));
        return std::string(tr("storage.io_error"));
    } catch (std::exception const& error) {
        logger.error(tr("advanced.failed", error.what()));
        return std::string(tr("job.unknown_error"));
    }
}

} // namespace creatorx
