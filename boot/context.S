/* JSPI preserves the wasm call stack. Save the separate linear C stack
 * in the outgoing thread's PCB and install the incoming one before JSPI
 * transfers control. This leaf routine must never allocate a C frame. */
	.globaltype	__stack_pointer, i64
	.functype	park (i32, i32, i32) -> ()
	.import_module	park, host
	.import_name	park, park
	.globl	switch_stacks
	.type	switch_stacks,@function
switch_stacks:
	.functype	switch_stacks (i64, i64, i32, i32, i32) -> ()
	local.get	0
	global.get	__stack_pointer
	i64.store	0
	local.get	1
	global.set	__stack_pointer
	local.get	2
	local.get	3
	local.get	4
	call	park
	end_function
