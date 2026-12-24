/* offsets.c - the workspace offsets header.s needs, from ipum.h (build.sh
   compiles this to assembler and keeps the "->" lines as .equ). */
#include <stddef.h>
#include "../ipum.h"
#include "../vpum.h"
#define O(name, field) __asm__ volatile("\n->" #name " %0" :: "i"(offsetof(ipum_ws, field)))
void offsets(void)
{
    O(WS_DEVICE, device);
    O(WS_HAL_CLEAR, hal_clear);
    O(WS_HAL_DISABLE, hal_disable);
    O(WS_HAL_SB, hal_sb);
#undef O
#define O(name, field) __asm__ volatile("\n->" #name " %0" :: "i"(offsetof(vpum_ws, field)))
    O(WS_V_DEVICE, device);
    O(WS_V_HAL_CLEAR, hal_clear);
    O(WS_V_HAL_DISABLE, hal_disable);
    O(WS_V_HAL_SB, hal_sb);
}
