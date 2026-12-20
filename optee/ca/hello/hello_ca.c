/* SPDX-License-Identifier: BSD-2-Clause */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <tee_client_api.h>
#include "hello_ta.h"

int main(void)
{
    TEEC_Context context;
    TEEC_Session session;
    TEEC_Operation operation;
    TEEC_Result result;
    TEEC_UUID uuid = TA_HELLO_UUID;
    uint32_t origin = 0u;
    uint8_t buffer[16];
    uint32_t i;

    memset(&context, 0, sizeof(context));
    memset(&session, 0, sizeof(session));
    memset(&operation, 0, sizeof(operation));
    memset(buffer, 0, sizeof(buffer));

    result = TEEC_InitializeContext(NULL, &context);
    if (TEEC_SUCCESS != result)
    {
        fprintf(stderr, "TEEC_InitializeContext failed: 0x%08x\n", result);
        return 1;
    }

    result = TEEC_OpenSession(&context, &session, &uuid,
                              TEEC_LOGIN_PUBLIC, NULL, NULL, &origin);
    if (TEEC_SUCCESS != result)
    {
        fprintf(stderr, "TEEC_OpenSession failed: 0x%08x (origin 0x%x)\n",
                result, origin);
        TEEC_FinalizeContext(&context);
        return 1;
    }

    operation.paramTypes = TEEC_PARAM_TYPES(TEEC_MEMREF_TEMP_OUTPUT,
                                            TEEC_NONE, TEEC_NONE, TEEC_NONE);
    operation.params[0].tmpref.buffer = buffer;
    operation.params[0].tmpref.size = sizeof(buffer);

    result = TEEC_InvokeCommand(&session, TA_HELLO_CMD_RANDOM, &operation,
                                &origin);
    if (TEEC_SUCCESS != result)
    {
        fprintf(stderr, "TEEC_InvokeCommand failed: 0x%08x (origin 0x%x)\n",
                result, origin);
    }
    else
    {
        printf("optee hello random:");
        for (i = 0u; i < sizeof(buffer); i++)
        {
            printf(" %02x", buffer[i]);
        }
        printf("\n");
    }

    TEEC_CloseSession(&session);
    TEEC_FinalizeContext(&context);
    return (TEEC_SUCCESS == result) ? 0 : 1;
}
