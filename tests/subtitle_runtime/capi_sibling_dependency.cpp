#include "tools/asr_host/capi/subrec_asr_capi.h"

extern "C" __declspec(dllexport) uint32_t SUBREC_ASR_CALL subrec_test_sibling_version(void)
{
    return SUBREC_ASR_CAPI_VERSION;
}
