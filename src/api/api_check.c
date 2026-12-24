/* cn_check: the check procedure, run as a statement of the connection. Its report is the result. */
#include <stdio.h>

#include "api_internal.h"

cn_status cn_check(cn_conn conn, uint32_t level, cn_result *report, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (report == nullptr || (level != CN_CHECK_PAGES && level != CN_CHECK_FULL)) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0,
                       "report is null, or the level is not CN_CHECK_PAGES or CN_CHECK_FULL");
        return api_error_out(err, &error);
    }
    report->v = 0;
    char text[256];
    const int len =
        snprintf(text, sizeof text,
                 "CALL algo.check(null, null, null, {level: %u}) YIELD severity, kind, page, keyspace, detail", level);
    cn_stmt stmt = {0};
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, (uint64_t)len, 0, &stmt, err);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, report, err);
    (void)cn_stmt_close(stmt);
    return status;
}
