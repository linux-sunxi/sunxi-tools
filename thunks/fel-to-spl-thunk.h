	/* <entry_point>: */
	0xea000015, /*        0:    b          5c <setup_stack>             */
	/* <stack_begin>: */
	0xffffffff, /*        4:    .word      0xffffffff                   */
	0xffffffff, /*        8:    .word      0xffffffff                   */
	0xffffffff, /*        c:    .word      0xffffffff                   */
	0xffffffff, /*       10:    .word      0xffffffff                   */
	0xffffffff, /*       14:    .word      0xffffffff                   */
	0xffffffff, /*       18:    .word      0xffffffff                   */
	0xffffffff, /*       1c:    .word      0xffffffff                   */
	0xffffffff, /*       20:    .word      0xffffffff                   */
	/* <stack_end>: */
	0xe1a00000, /*       24:    nop                                     */
	/* <swap_all_buffers>: */
	0xe28f40f0, /*       28:    add        r4, pc, #240                 */
	/* <swap_next_buffer>: */
	0xe4940004, /*       2c:    ldr        r0, [r4], #4                 */
	0xe4941004, /*       30:    ldr        r1, [r4], #4                 */
	0xe4946004, /*       34:    ldr        r6, [r4], #4                 */
	0xe3560000, /*       38:    cmp        r6, #0                       */
	0x012fff1e, /*       3c:    bxeq       lr                           */
	/* <swap_next_word>: */
	0xe5902000, /*       40:    ldr        r2, [r0]                     */
	0xe5913000, /*       44:    ldr        r3, [r1]                     */
	0xe2566004, /*       48:    subs       r6, r6, #4                   */
	0xe4812004, /*       4c:    str        r2, [r1], #4                 */
	0xe4803004, /*       50:    str        r3, [r0], #4                 */
	0x1afffff9, /*       54:    bne        40 <swap_next_word>          */
	0xeafffff3, /*       58:    b          2c <swap_next_buffer>        */
	/* <setup_stack>: */
	0xe59f80b8, /*       5c:    ldr        r8, [pc, #184]               */
	0xe24f0044, /*       60:    sub        r0, pc, #68                  */
	0xe520d004, /*       64:    str        sp, [r0, #-4]!               */
	0xe1a0d000, /*       68:    mov        sp, r0                       */
	0xe10f2000, /*       6c:    mrs        r2, CPSR                     */
	0xe92d4004, /*       70:    push       {r2, lr}                     */
	0xe38220c0, /*       74:    orr        r2, r2, #192                 */
	0xe121f002, /*       78:    msr        CPSR_c, r2                   */
	0xee112f10, /*       7c:    mrc        15, 0, r2, cr1, cr0, {0}     */
	0xe3120004, /*       80:    tst        r2, #4                       */
	0x03120a01, /*       84:    tsteq      r2, #4096                    */
	0x1a000012, /*       88:    bne        d8 <cache_is_unsupported>    */
	0xebffffe5, /*       8c:    bl         28 <swap_all_buffers>        */
	/* <verify_checksum>: */
	0xe28f2074, /*       90:    add        r2, pc, #116                 */
	0xe89200a1, /*       94:    ldm        r2, {r0, r5, r7}             */
	/* <check_next_word>: */
	0xe4902004, /*       98:    ldr        r2, [r0], #4                 */
	0xe0477002, /*       9c:    sub        r7, r7, r2                   */
	0xe2555004, /*       a0:    subs       r5, r5, #4                   */
	0x1afffffb, /*       a4:    bne        98 <check_next_word>         */
	0xe3570000, /*       a8:    cmp        r7, #0                       */
	0x1a00000c, /*       ac:    bne        e4 <checksum_is_bad>         */
	0xe59f2048, /*       b0:    ldr        r2, [pc, #72]                */
	0xe5882000, /*       b4:    str        r2, [r8]                     */
	0xee072f9a, /*       b8:    mcr        15, 0, r2, cr7, cr10, {4}    */
	0xee102f10, /*       bc:    mrc        15, 0, r2, cr0, cr0, {0}     */
	0xe202280f, /*       c0:    and        r2, r2, #983040              */
	0xe3520806, /*       c4:    cmp        r2, #393216                  */
	0xce072f95, /*       c8:    mcrgt      15, 0, r2, cr7, cr5, {4}     */
	0xe59f2044, /*       cc:    ldr        r2, [pc, #68]                */
	0xe12fff32, /*       d0:    blx        r2                           */
	0xea000004, /*       d4:    b          ec <return_to_fel>           */
	/* <cache_is_unsupported>: */
	0xe59f2024, /*       d8:    ldr        r2, [pc, #36]                */
	0xe5882000, /*       dc:    str        r2, [r8]                     */
	0xea000002, /*       e0:    b          f0 <return_to_fel_noswap>    */
	/* <checksum_is_bad>: */
	0xe59f201c, /*       e4:    ldr        r2, [pc, #28]                */
	0xe5882000, /*       e8:    str        r2, [r8]                     */
	/* <return_to_fel>: */
	0xebffffcd, /*       ec:    bl         28 <swap_all_buffers>        */
	/* <return_to_fel_noswap>: */
	0xe8bd4004, /*       f0:    pop        {r2, lr}                     */
	0xe121f002, /*       f4:    msr        CPSR_c, r2                   */
	0xe59dd000, /*       f8:    ldr        sp, [sp]                     */
	0xe12fff1e, /*       fc:    bx         lr                           */
	/* <fel_str>: */
	0x4c45462e, /*      100:    .word      0x4c45462e                   */
	/* <cache_enabled_str>: */
	0x3f3f3f2e, /*      104:    .word      0x3f3f3f2e                   */
	/* <checksum_failed_str>: */
	0x4441422e, /*      108:    .word      0x4441422e                   */
