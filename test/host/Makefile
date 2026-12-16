TMPDIR ?= /tmp
# cJSON for timeline_json.c, from the ESP-IDF checkout the firmware builds with.
CJSON ?= $(HOME)/esp/esp-idf/components/json/cJSON

.PHONY: test
test:
	cc -std=c11 -Wall -Werror -I../../main ../../main/ai_access.c test_ai_access.c -o $(TMPDIR)/test_ai_access && $(TMPDIR)/test_ai_access
	cc -std=c11 -Wall -Werror -I../../main ../../main/scene_order.c test_single_button.c -o $(TMPDIR)/test_single_button && $(TMPDIR)/test_single_button
	cc -std=c11 -Wall -Werror -I../../main ../../main/scene_file_name.c test_scene_file_name.c -o $(TMPDIR)/test_scene_file_name && $(TMPDIR)/test_scene_file_name
	cc -std=c11 -Wall -Werror -I../../main ../../main/js_file_name.c test_js_file_name.c -o $(TMPDIR)/test_js_file_name && $(TMPDIR)/test_js_file_name
	cc -std=c11 -Wall -Werror -I../../main test_time_policy.c -o $(TMPDIR)/test_time_policy && $(TMPDIR)/test_time_policy
	cc -std=c11 -Wall -Werror -I../../main -I$(CJSON) $(CJSON)/cJSON.c test_timeline.c -o $(TMPDIR)/test_timeline && $(TMPDIR)/test_timeline
	cc -std=c11 -Wall -Werror -Istubs -I../../components/plbc ../../components/plbc/serialize.c test_plbc_serialize.c -o $(TMPDIR)/test_plbc_serialize && $(TMPDIR)/test_plbc_serialize
