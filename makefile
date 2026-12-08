# CONFIGURE TOOL CHAIN
CC 		:= 	gcc-9
LD 		:= 	ld
OBJCOPY := 	objcopy
AS 		:=	as
NAS 	:= 	nasm
HOSTCC  ?= cc
# QEMU	:= 	qemu-system-x86_64 no more QEMU There is some bug on Int 13h
SMP_BOCHS   := bin/tools/bochs-smp
DEFAULT_BOCHS := $(SMP_BOCHS)
BOCHS       ?= $(DEFAULT_BOCHS)
BOCHSFILE 	:= ./bochsrc.floppy
VM_DISPLAY  ?= $(if $(DISPLAY),x,nogui)
CHECK_CPUS  ?= 1 2 4
# Bochs supports up to eight cores per socket.
CPU_TOPOLOGY = $(if $(filter 1 2 3 4 5 6 7 8,$(CPUS)),1:$(CPUS):1,$(CPUS):1:1)

PIC		:= 	APIC
FLOPPY 	:= 	FLOPPY_DMA


CPFLAGS :=  -I elf64-x86-64 -S -R ".eh_frame" -R ".comment"

# <float.h>, <iso646.h>, <limits.h>, <stdalign.h>, <stdarg.h>, 
# <stdbool.h>, <stddef.h>, <stdint.h>, and <stdnoreturn.h> could be useful in freestanding. 
# You should be familiar with these headers as they contain useful declarations you shouldn't do yourself. 
# GCC also comes with additional freestanding headers for CPUID, SSE and such.
CFLAGS 		:= 	-mno-red-zone -mcmodel=large -fno-builtin -m64 -ffreestanding -g -Wall -Wextra -MMD -MP -O0 -fvar-tracking -D$(PIC) -D$(FLOPPY) $(EXTRA_CFLAGS)

LDFLAGS 	:=   -b elf64-x86-64 -z muldefs
ASFLAGS 	:=  
NASFLAGS	:= 


# SOME DIRECTORIES AND SOME FILES
BIOSDIR		:= 	bootloader
KENRELDIR	:= 	kernel
TESTDIR 	:= 	kernel/test
OBJDIR 		:= 	build
BINDIR 		:= 	bin
USERDIR		:= 	user

# Quoted project headers are resolved in the context of their build target.
KERNEL_CPPFLAGS := -iquote $(KENRELDIR) -iquote $(KENRELDIR)/memory -iquote .
USER_CPPFLAGS   := -iquote $(USERDIR) -iquote .

# THIS IS AN ELF
TARGET		:= 	$(BINDIR)/system.bin
USER_TARGET	:= 	$(BINDIR)/user.bin

KERNELBIN	:= 	$(BINDIR)/kernel.bin
INITBIN		:= 	$(BINDIR)/init.bin

KERNEL_SRCS  	:= 	$(wildcard $(KENRELDIR)/*.c $(KENRELDIR)/memory/*.c $(KENRELDIR)/utils/*.c)
USER_SRCS  		:= 	$(wildcard $(USERDIR)/*.c)
AS_SRCS 	:=	$(wildcard $(KENRELDIR)/*.S)
TEST_SRCS 	:=	$(wildcard $(TESTDIR)/*.c)
NAS_SRCS	:= 	$(wildcard $(BIOSDIR)/*.asm)

OBJS    	:= 	$(patsubst $(KENRELDIR)/%.c,$(OBJDIR)/%.o,$(KERNEL_SRCS)) \
           		$(patsubst $(KENRELDIR)/%.S,$(OBJDIR)/%.o,$(AS_SRCS))\
				$(patsubst $(TESTDIR)/%.c,$(OBJDIR)/%.o,$(TEST_SRCS)) \

ifneq ($(filter -DTALIOS_ALLOCATOR_CHECK,$(EXTRA_CFLAGS)),)
OBJS += $(OBJDIR)/allocator_check.o
endif

USER_OBJS	:= 	$(patsubst $(USERDIR)/%.c,$(OBJDIR)/%_user.o,$(USER_SRCS))


TEST		:= 	$(patsubst $(TESTDIR)/%.c,$(OBJDIR)/%.o,$(TEST_SRCS))

BOOTLOADER	:= 	$(patsubst $(BIOSDIR)/%.asm,$(BINDIR)/%.bin,$(NAS_SRCS))

DEPS    	:= 	$(OBJS:.o=.d)

USER_DEPS	:= 	$(USER_OBJS:.o=.d)

#BOOTLOADER ASSMBLE RULE
$(BINDIR)/%.bin: $(BIOSDIR)/%.asm | $(BINDIR)
	$(NAS) $(NASFLAGS) $< -o $@

# KERNEL COMPILE RULE
$(OBJDIR)/%.o: $(KENRELDIR)/%.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(KERNEL_CPPFLAGS) $(CFLAGS) -mgeneral-regs-only -c $< -o $@


# USER COMPILE RULE
$(OBJDIR)/%_user.o: $(USERDIR)/%.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(USER_CPPFLAGS) $(CFLAGS) -c $< -o $@

# TEST COMPILE RULE
$(OBJDIR)/allocator_check.o: checks/allocator.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(KERNEL_CPPFLAGS) $(CFLAGS) -mgeneral-regs-only -c $< -o $@

$(OBJDIR)/%.o: $(TESTDIR)/%.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(KERNEL_CPPFLAGS) $(CFLAGS) -mgeneral-regs-only -c $< -o $@

# HEAD ASSMBLE RULE
$(OBJDIR)/%.o: $(KENRELDIR)/%.S | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(KERNEL_CPPFLAGS) $(CFLAGS) -c $< -o $@

# LINKER
$(TARGET): $(OBJS) $(KENRELDIR)/kernel.lds | $(BINDIR)
	$(LD) $(LDFLAGS) -T $(KENRELDIR)/kernel.lds -o $@ $(OBJS)

# Preserve subsystem paths for object and dependency files.
$(filter $(OBJDIR)/memory/%,$(OBJS)): | $(OBJDIR)/memory
$(filter $(OBJDIR)/utils/%,$(OBJS)): | $(OBJDIR)/utils

# FOR USER
$(USER_TARGET): $(USER_OBJS) $(USERDIR)/user.lds | $(BINDIR)
	$(LD) $(LDFLAGS) -T $(USERDIR)/user.lds -o $@ $(USER_OBJS)

$(OBJDIR) $(OBJDIR)/memory $(OBJDIR)/utils $(BINDIR):
	mkdir -p $@

$(KERNELBIN): $(TARGET)
	$(OBJCOPY) $(CPFLAGS) -O binary $< $@

$(INITBIN): $(USER_TARGET) | $(BINDIR)
	$(OBJCOPY) $(CPFLAGS) -O binary $< $@

.PHONY: all
all: $(KERNELBIN) $(BOOTLOADER) $(INITBIN)

.PHONY: compdb compile_commands.json compdb-inputs
compdb: compile_commands.json

compile_commands.json:
	@python3 tools/compile_commands.py "$(MAKE)" "$@"

# Dry-run inputs include the optional kernel check and the guest and host tests.
compdb-inputs: $(OBJS) $(USER_OBJS) $(OBJDIR)/allocator_check.o \
               $(OBJDIR)/vmcheck.o $(OBJDIR)/schedcheck.o $(OBJDIR)/pagercheck.o \
               $(patsubst checks/exp_%.c,$(OBJDIR)/exp_guest_%.o,$(wildcard checks/exp_*.c)) \
               $(OBJDIR)/check-heap $(OBJDIR)/check-hash

.PHONY: check-heap
check-heap: $(OBJDIR)/check-heap
	$<

$(OBJDIR)/check-heap: checks/min_heap.c kernel/utils/min_heap.c kernel/utils/min_heap.h kernel/utils/container.h | $(OBJDIR)
	$(HOSTCC) $(CPPFLAGS) -iquote $(KENRELDIR) -std=c11 -O2 -Wall -Wextra -Werror $(filter %.c,$^) -o $@

.PHONY: check-hash
check-hash: $(OBJDIR)/check-hash
	$<

$(OBJDIR)/check-hash: checks/hash_table.c kernel/utils/hash_table.h kernel/utils/list.h kernel/utils/container.h | $(OBJDIR)
	$(HOSTCC) $(CPPFLAGS) -iquote $(KENRELDIR) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

.PHONY: check-vm
check-vm: CPUS ?= 1
check-vm: $(filter $(SMP_BOCHS),$(BOCHS))
	python3 checks/run_vm.py --bochs "$(BOCHS)" --cpus $(CPUS)

.PHONY: check-sched
check-sched: $(filter $(SMP_BOCHS),$(BOCHS))
	python3 checks/run_vm.py --sched --bochs "$(BOCHS)" --cpus $(CHECK_CPUS)

.PHONY: experiments
experiments: $(filter $(SMP_BOCHS),$(BOCHS))
	python3 -B checks/run_experiments.py --bochs "$(BOCHS)" $(EXPERIMENT_ARGS)

$(OBJDIR)/exp_guest_%.o: checks/exp_%.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(USER_CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BINDIR)/exp_%.elf: $(OBJDIR)/exp_guest_%.o $(OBJDIR)/lib_user.o $(OBJDIR)/printf_user.o $(OBJDIR)/string_user.o $(USERDIR)/user.lds | $(BINDIR)
	$(LD) $(LDFLAGS) -T $(USERDIR)/user.lds -o $@ $(filter %.o,$^)

$(BINDIR)/exp_%.bin: $(BINDIR)/exp_%.elf
	$(OBJCOPY) $(CPFLAGS) -O binary $< $@

.PHONY: check-pager pagercheck
check-pager: $(filter $(SMP_BOCHS),$(BOCHS))
	python3 -B checks/run_vm.py --pager --bochs "$(BOCHS)" --cpus $(CHECK_CPUS)

pagercheck: $(BINDIR)/pagercheck.bin

$(OBJDIR)/pagercheck.o: checks/pager.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(USER_CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BINDIR)/pagercheck.elf: $(OBJDIR)/pagercheck.o $(OBJDIR)/lib_user.o $(OBJDIR)/printf_user.o $(OBJDIR)/string_user.o $(USERDIR)/user.lds | $(BINDIR)
	$(LD) $(LDFLAGS) -T $(USERDIR)/user.lds -o $@ $(filter %.o,$^)

$(BINDIR)/pagercheck.bin: $(BINDIR)/pagercheck.elf
	$(OBJCOPY) $(CPFLAGS) -O binary $< $@

.PHONY: vmcheck
vmcheck: $(BINDIR)/vmcheck.bin

$(OBJDIR)/vmcheck.o: checks/vm.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(USER_CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BINDIR)/vmcheck.elf: $(OBJDIR)/vmcheck.o $(OBJDIR)/lib_user.o $(OBJDIR)/malloc_user.o $(USERDIR)/user.lds | $(BINDIR)
	$(LD) $(LDFLAGS) -T $(USERDIR)/user.lds -o $@ $(filter %.o,$^)

$(BINDIR)/vmcheck.bin: $(BINDIR)/vmcheck.elf
	$(OBJCOPY) $(CPFLAGS) -O binary $< $@

.PHONY: schedcheck
schedcheck: $(BINDIR)/schedcheck.bin

$(OBJDIR)/schedcheck.o: checks/sched.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(USER_CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BINDIR)/schedcheck.elf: $(OBJDIR)/schedcheck.o $(OBJDIR)/lib_user.o $(OBJDIR)/printf_user.o $(OBJDIR)/string_user.o $(USERDIR)/user.lds | $(BINDIR)
	$(LD) $(LDFLAGS) -T $(USERDIR)/user.lds -o $@ $(filter %.o,$^)

$(BINDIR)/schedcheck.bin: $(BINDIR)/schedcheck.elf
	$(OBJCOPY) $(CPFLAGS) -O binary $< $@

$(SMP_BOCHS): tools/build_bochs_smp.sh
	bash $< "$@"

.PHONY: run
run: CPUS ?= 8
run: compdb $(BOCHSFILE) $(filter $(SMP_BOCHS),$(BOCHS))
	$(MAKE) --no-print-directory OBJDIR="$(OBJDIR)/vm/obj" BINDIR="$(OBJDIR)/vm/bin" EXTRA_CFLAGS="$(EXTRA_CFLAGS) -DTALIOS_DEBUG_E9" all
	bash tools/start_vm.sh "$(OBJDIR)/vm/bin" "$(BOCHS)" -q -f "$(BOCHSFILE)" \
		'cpu: count=$(CPU_TOPOLOGY)' 'display_library: $(VM_DISPLAY)' 'log: $(OBJDIR)/vm/bochs.log' \
		$(if $(filter nogui,$(VM_DISPLAY)),'panic: action=fatal')

.PHONY: debug
debug: CPUS ?= 1
debug: DEFAULT_BOCHS := bochs
debug: all $(BOCHSFILE)
	bash tools/start_vm.sh "$(BINDIR)" "$(BOCHS)" -q -f "$(BOCHSFILE)" \
		'cpu: count=$(CPU_TOPOLOGY)' 'display_library: $(VM_DISPLAY)' 'gdbstub: enabled=1, port=1234'

.PHONY: clean
clean:
	rm -rf $(OBJDIR) $(BINDIR)/*.bin

# head: 	$K/head.S
# 	gcc -E $K/head.S > head.s
# 	as 	-o head.o head.s
# 	rm 	head.s

# main: 	$K/main.c
# 	gcc -mcmodel=large -fno-builtin -m64 -ffreestanding -c -o main.o $K/main.c -g3 -O0 -Wall -Wextra -Werror -I.

# system: head main
# 	ld -b elf64-x86-64 -o system head.o main.o -T kernel.lds
	
# all: system
# 	objcopy -I elf64-x86-64 -S -R ".eh_frame" -R ".comment" -O binary system kernel.bin

# debug: system
# 	objcopy -I elf64-x86-64 -O binary system kernel.bin

# clean: 
# 	rm -f *.o system kernel.bin

-include $(DEPS) $(USER_DEPS) $(OBJDIR)/vmcheck.d $(OBJDIR)/schedcheck.d $(OBJDIR)/pagercheck.d
-include $(addprefix $(OBJDIR)/exp_guest_,$(addsuffix .d,memory sched tlb))
