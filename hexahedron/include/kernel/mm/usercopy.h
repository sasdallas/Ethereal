/**
 * @file hexahedron/include/kernel/mm/usercopy.h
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

#ifndef KERNEL_MM_USERCOPY_H
#define KERNEL_MM_USERCOPY_H

/**** INCLUDES ****/
#include <stdint.h>
#include <stddef.h>
#include <kernel/mm/arch_mmu.h>

/**** FUNCTIONS ****/

/**
 * @brief Copy memory to usermode
 * @param user The usermode buffer to copy to
 * @param mem The kernel memory to copy from
 * @param size The amount of memory to copy
 * @returns 0 on success, -EFAULT on fault
 */
int usercopy_to(void *user, void *mem, size_t size);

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
int usercopy_from(void *mem, void *user, size_t size);

#endif
