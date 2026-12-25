#pragma once

#include "services/ai/model/cmodel_chat_priv.h"

cm_client_t* ai_cmodel_priv_get_or_create_cm_client(ai_cmodel_client_t* st,
                                                    const char*         model,
                                                    int                 timeout_ms,
                                                    cm_error_t*         err,
                                                    cm_status_t*        out_rc);
