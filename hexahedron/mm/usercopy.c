/**
 * @file hexahedron/mm/usercopy.c
 * @brief Usermode copy manager
 * 
 * 
 * @copyright
 * This file is part of the Hexahedron kernel, which is part of the Ethereal Operating System.
 * It is released under the terms of the BSD 3-clause license.
 * Please see the LICENSE file in the main repository for more details.
 * 
 * Copyright (C) 2026 Samuel Stuart
 */

#include <kernel/mm/usercopy.h>
#include <kernel/processor_data.h>

/**
 * @brief Copy memory to usermode
 * @param user The usermode buffer to copy to
 * @param mem The kernel memory to copy from
 * @param size The amount of memory to copy
 * @returns 0 on success, -EFAULT on fault
 */
int usercopy_to(void *user, void *mem, size_t size) {
    int irq = hal_setInterruptState(HAL_INTERRUPTS_DISABLED);
    
    arch_userfault_context_t ctx = { 0 };
    int retval = arch_save_userfault(&ctx);
    if (retval != 0) {
        return retval;
    }

    current_cpu->userctx = &ctx;
    memcpy(user, mem, size);
    current_cpu->userctx = NULL;

    hal_setInterruptState(irq);
    return 0;
}

/**
 * @brief Copy memory from usermode
 * @param mem The kernel memory to copy into
 * @param user The usermode memory to copy from
 * @param size The amount of memory to copy
 * @returns 0 on success, -EFAULT on fault
 * 
 * Note this requires IRQs on, as paged out usermode memory still can't be paged
 * back in.
 */
int usercopy_from(void *mem, void *user, size_t size) {
    int irq = hal_setInterruptState(HAL_INTERRUPTS_DISABLED);
    
    arch_userfault_context_t ctx = { 0 };
    int retval = arch_save_userfault(&ctx);
    if (retval != 0) {
        return retval;
    }

    current_cpu->userctx = &ctx;
    memcpy(mem, user, size);
    current_cpu->userctx = NULL;

    hal_setInterruptState(irq);
    return 0;
}
