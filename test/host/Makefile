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
	python3 ../../scripts/gen_hardcoded.py --form tower --src-dir ../../hardcoded --out-dir $(TMPDIR)/hc_gen
	cc -std=c11 -Wall -Werror -Istubs -I../../main -I$(TMPDIR)/hc_gen $(TMPDIR)/hc_gen/carousel_params.c $(TMPDIR)/hc_gen/dynfire_params.c test_hardcoded_params.c -o $(TMPDIR)/test_hardcoded_params && $(TMPDIR)/test_hardcoded_params
	cc -std=c11 -O1 -Wall -Werror -I../../main ../../main/swarm_order.c test_swarm_order.c -o $(TMPDIR)/test_swarm_order && $(TMPDIR)/test_swarm_order
	cc -std=c11 -O1 -Wall -Werror -I../../main ../../main/swarm_ver.c test_swarm_ver.c -o $(TMPDIR)/test_swarm_ver && $(TMPDIR)/test_swarm_ver
	cc -std=c11 -Wall -Werror -I../../main ../../main/http_slowest.c test_http_slowest.c -o $(TMPDIR)/test_http_slowest && $(TMPDIR)/test_http_slowest
	cc -std=c11 -Wall -Werror -I../../main test_net_name.c -o $(TMPDIR)/test_net_name && $(TMPDIR)/test_net_name
	cc -std=c11 -Wall -Werror -I../../main -I$(CJSON) $(CJSON)/cJSON.c ../../main/form_text.c test_form_text.c -o $(TMPDIR)/test_form_text && $(TMPDIR)/test_form_text
	cc -std=c11 -Wall -Werror -I../../main ../../main/form_text.c ../../main/form_map.c test_form_map.c -o $(TMPDIR)/test_form_map && $(TMPDIR)/test_form_map
	cc -std=c11 -Wall -Werror -Wno-unused-function -Istubs -I../../components/plbc ../../components/plbc/compile.c ../../components/plbc/vm.c ../../components/plbc/serialize.c test_plbc_segments.c -lm -o $(TMPDIR)/test_plbc_segments && $(TMPDIR)/test_plbc_segments
	cc -std=c11 -Wall -Werror -I../../main test_lamp_form_decide.c -o $(TMPDIR)/test_lamp_form_decide && $(TMPDIR)/test_lamp_form_decide
