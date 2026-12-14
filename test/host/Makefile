TMPDIR ?= /tmp

.PHONY: test
test:
	cc -std=c11 -Wall -Werror -I../../main ../../main/ai_access.c test_ai_access.c -o $(TMPDIR)/test_ai_access && $(TMPDIR)/test_ai_access
	cc -std=c11 -Wall -Werror -I../../main ../../main/scene_order.c test_single_button.c -o $(TMPDIR)/test_single_button && $(TMPDIR)/test_single_button
	cc -std=c11 -Wall -Werror -I../../main test_time_policy.c -o $(TMPDIR)/test_time_policy && $(TMPDIR)/test_time_policy
	cc -std=c11 -Wall -Werror -I../../main test_timeline.c -o $(TMPDIR)/test_timeline && $(TMPDIR)/test_timeline
