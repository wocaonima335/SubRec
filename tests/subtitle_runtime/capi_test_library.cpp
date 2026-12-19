#include "tools/asr_host/capi/subrec_asr_capi.h"

extern "C" {
#ifdef SUBREC_TEST_SIBLING_DEPENDENCY
__declspec(dllimport) uint32_t SUBREC_ASR_CALL subrec_test_sibling_version(void);
#endif

uint32_t SUBREC_ASR_CALL subrec_asr_get_api_version(void)
{
#ifdef SUBREC_TEST_WRONG_VERSION
    return SUBREC_ASR_CAPI_VERSION + 1;
#elif defined(SUBREC_TEST_SIBLING_DEPENDENCY)
    return subrec_test_sibling_version();
#else
    return SUBREC_ASR_CAPI_VERSION;
#endif
}

void SUBREC_ASR_CALL subrec_asr_set_log_callback(subrec_asr_log_fn, void *) {}
subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_create(const subrec_asr_config *, subrec_asr_engine **)
{
    return SUBREC_ASR_E_NOT_READY;
}
void SUBREC_ASR_CALL subrec_asr_engine_destroy(subrec_asr_engine *) {}
subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_accept(subrec_asr_engine *, const float *, size_t, int64_t)
{
    return SUBREC_ASR_E_NOT_READY;
}
subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_mark_boundary(subrec_asr_engine *, int64_t)
{
    return SUBREC_ASR_E_NOT_READY;
}
subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_poll(subrec_asr_engine *, subrec_asr_result *, int32_t *)
{
    return SUBREC_ASR_E_NOT_READY;
}
subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_flush(subrec_asr_engine *)
{
    return SUBREC_ASR_E_NOT_READY;
}
void SUBREC_ASR_CALL subrec_asr_engine_request_cancel(subrec_asr_engine *) {}
uint32_t SUBREC_ASR_CALL subrec_asr_last_error(char *, uint32_t) { return 0; }
}
