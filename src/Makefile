CFLAGS=-std=c11 -g -I.

SRCS=$(sort $(filter-out funcs.c,$(wildcard *.c */*.c)))
OBJS=$(SRCS:.c=.o)
LSP_SRCS=$(sort $(wildcard lsp/*.c))
LSP_OBJS=$(LSP_SRCS:.c=.o)
COMMON_OBJS=$(filter-out main.o $(LSP_OBJS),$(OBJS))

all: spell spell-lsp

spell: $(COMMON_OBJS) main.o
	$(CC) -o spell $(COMMON_OBJS) main.o $(LDFLAGS)

spell-lsp: $(COMMON_OBJS) $(LSP_OBJS)
	$(CC) -o spell-lsp $(COMMON_OBJS) $(LSP_OBJS) $(LDFLAGS)

$(OBJS): spell.h
parse/parse.o parse/expr.o typecheck/typecheck.o typecheck/range_proof.o typecheck/drop.o typecheck/generation.o typecheck/loops.o typecheck/borrow.o: parse/parse_internal.h
typecheck/typecheck.o typecheck/types.o typecheck/generics.o typecheck/memo.o typecheck/range_proof.o typecheck/drop.o typecheck/generation.o typecheck/loops.o typecheck/borrow.o: typecheck/typecheck_internal.h
codegen/codegen.o codegen/asm_runtime_io.o codegen/asm_runtime_str.o codegen/asm_runtime_array.o codegen/asm_runtime_mem.o codegen/asm_runtime_error.o: codegen/codegen_internal.h
$(LSP_OBJS): lsp/lsp_diagnostics.h
lsp/lsp.o lsp/lsp_semantic.o lsp/lsp_hover.o: lsp/lsp_internal.h

print-common-objs:
	@printf '%s\n' $(COMMON_OBJS)

test: spell
	./test.sh

clean:
	rm -f spell spell-lsp *.o */*.o *~ tmp*

.PHONY: all test clean print-common-objs
