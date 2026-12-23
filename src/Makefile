CFLAGS=-std=c11 -O2 -g -I.

SRCS=$(sort $(filter-out funcs.c,$(wildcard *.c */*.c)))
OBJS=$(SRCS:.c=.o)
LSP_SRCS=$(sort $(wildcard lsp/*.c))
LSP_OBJS=$(LSP_SRCS:.c=.o)
TYPECHECK_OBJS=$(filter typecheck/%.o,$(OBJS))
COMMON_OBJS=$(filter-out main.o run.o $(LSP_OBJS),$(OBJS))

all: spell spell-lsp

spell: $(COMMON_OBJS) main.o run.o
	$(CC) -o spell $(COMMON_OBJS) main.o run.o $(LDFLAGS)

spell-lsp: $(COMMON_OBJS) $(LSP_OBJS)
	$(CC) -o spell-lsp $(COMMON_OBJS) $(LSP_OBJS) $(LDFLAGS)

asm-post: spell asm_post.sp prelude.sp $(wildcard std/*.sp)
	./spell -o $@ asm_post.sp

spell-raw: $(COMMON_OBJS) main-raw.o run.o
	$(CC) -o $@ $(COMMON_OBJS) main-raw.o run.o $(LDFLAGS)

main-raw.o: main.c spell.h common/context.h run.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -DSPELL_TEST_RAW_ASM -c -o $@ main.c

$(OBJS): spell.h common/context.h
hir/hir.o: hir/hir.h
mir/mir.o mir/mir_opt.o mir/mir_analysis.o: mir/mir.h hir/hir.h
lir/lir.o: lir/lir.h mir/mir.h hir/hir.h
codegen/codegen.o: hir/hir.h mir/mir.h lir/lir.h
main.o run.o codegen/codegen.o codegen/asm_runtime_error.o: run.h
parse/parse.o parse/expr.o typecheck/typecheck.o typecheck/range_proof.o typecheck/drop.o typecheck/generation.o typecheck/loops.o typecheck/borrow.o typecheck/aggregate.o: parse/parse_internal.h
$(TYPECHECK_OBJS): typecheck/typecheck_internal.h
codegen/codegen.o codegen/asm_runtime_io.o codegen/asm_runtime_str.o codegen/asm_runtime_array.o codegen/asm_runtime_mem.o codegen/asm_runtime_error.o: codegen/codegen_internal.h
$(LSP_OBJS): lsp/lsp_diagnostics.h
lsp/lsp.o lsp/lsp_semantic.o lsp/lsp_hover.o: lsp/lsp_internal.h

print-common-objs:
	@printf '%s\n' $(COMMON_OBJS)

test: all
	python3 ../tests/run.py

clean:
	rm -f spell spell-lsp spell-raw asm-post asm-post.s *.o */*.o *~ tmp*

.PHONY: all test clean print-common-objs
