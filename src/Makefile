CFLAGS=-std=c11 -g

SRCS=$(filter-out funcs.c,$(wildcard *.c))
OBJS=$(SRCS:.c=.o)
LSP_OBJS=lsp.o lsp_diagnostics.o lsp_semantic.o
COMMON_OBJS=$(filter-out main.o $(LSP_OBJS),$(OBJS))

all: spell spell-lsp

spell: $(COMMON_OBJS) main.o
	$(CC) -o spell $(COMMON_OBJS) main.o $(LDFLAGS)

spell-lsp: $(COMMON_OBJS) $(LSP_OBJS)
	$(CC) -o spell-lsp $(COMMON_OBJS) $(LSP_OBJS) $(LDFLAGS)

$(OBJS): spell.h
codegen.o asm_runtime_io.o asm_runtime_str.o asm_runtime_array.o asm_runtime_mem.o asm_runtime_error.o: codegen_internal.h
$(LSP_OBJS): lsp_diagnostics.h
lsp.o lsp_semantic.o: lsp_internal.h

test: spell
	./test.sh

clean:
	rm -f spell spell-lsp *.o *~ tmp*

.PHONY: test clean
