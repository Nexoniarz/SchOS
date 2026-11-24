# Calculator's engine on the build machine: precedence, functions and their
# edge cases, programmer arithmetic in every word size and base, units, and
# what every error says (Tests/test_engine.c). No display needed.
$(BUILD)/calc-test: app/Calculator/Tests/test_engine.c app/Calculator/Sources/engine.c \
		app/Calculator/Sources/units.c app/Calculator/Sources/engine.h app/Calculator/Sources/units.h
	@mkdir -p $(BUILD)
	$(HOSTCC) $(HOSTCFLAGS) -std=c11 -D_GNU_SOURCE -Iapp/Calculator/Sources -o $@ $(filter %.c,$^) -lm
calc-check: $(BUILD)/calc-test
	$(BUILD)/calc-test
.PHONY: calc-check
