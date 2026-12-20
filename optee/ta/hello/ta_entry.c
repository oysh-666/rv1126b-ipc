/* SPDX-License-Identifier: BSD-2-Clause */
#include <tee_internal_api.h>
#include <tee_internal_api_extensions.h>
#include "hello_ta.h"
#include "rk_public_api/rk_trng_api.h"

TEE_Result TA_CreateEntryPoint(void)
{
    return TEE_SUCCESS;
}

void TA_DestroyEntryPoint(void)
{
    return;
}

TEE_Result TA_OpenSessionEntryPoint(uint32_t param_types,
                                    TEE_Param params[4], void **sess_ctx)
{
    (void)param_types;
    (void)params;
    (void)sess_ctx;
    return TEE_SUCCESS;
}

void TA_CloseSessionEntryPoint(void *sess_ctx)
{
    (void)sess_ctx;
    return;
}

TEE_Result TA_InvokeCommandEntryPoint(void *sess_ctx, uint32_t cmd_id,
                                      uint32_t param_types,
                                      TEE_Param params[4])
{
    (void)sess_ctx;

    if (TEE_PARAM_TYPES(TEE_PARAM_TYPE_MEMREF_OUTPUT,
                        TEE_PARAM_TYPE_NONE,
                        TEE_PARAM_TYPE_NONE,
                        TEE_PARAM_TYPE_NONE) != param_types)
    {
        return TEE_ERROR_BAD_PARAMETERS;
    }

    if ((NULL == params[0].memref.buffer) || (0u == params[0].memref.size))
    {
        return TEE_ERROR_BAD_PARAMETERS;
    }

    if (TA_HELLO_CMD_FIXED == cmd_id)
    {
        uint32_t i;

        for (i = 0u; i < params[0].memref.size; i++)
        {
            ((uint8_t *)params[0].memref.buffer)[i] = (uint8_t)(0x10u + i);
        }
        return TEE_SUCCESS;
    }

    if (TA_HELLO_CMD_RANDOM == cmd_id)
    {
        if (TEE_SUCCESS != rk_get_trng(params[0].memref.buffer, params[0].memref.size))
        {
            return TEE_ERROR_GENERIC;
        }
        return TEE_SUCCESS;
    }

    return TEE_ERROR_NOT_SUPPORTED;
}
