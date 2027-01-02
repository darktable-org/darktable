/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

// checks tool arguments against the schemas in data/mcp_tools.json, without
// starting darktable: only mcp_tools.c's own functions run here

#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include <cmocka.h>

#include "mcp/mcp_tools.c"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

static int _setup(void **state)
{
  (void)state;
  return mcp_tools_load(MCP_TOOLS_JSON) > 0 ? 0 : -1;
}

// the message for a call of `tool` with these arguments, NULL when they fit
static char *_check(const char *tool, const char *args)
{
  JsonNode *node = json_from_string(args, NULL);
  assert_non_null(node);
  _strip_nulls(node);
  JsonObject *meta = _tool_meta(tool);
  assert_non_null(meta);
  char *err = _check_schema(json_object_get_object_member(meta, "inputSchema"),
                            node, tool);
  json_node_unref(node);
  return err;
}

static void _accepts(const char *tool, const char *args)
{
  char *err = _check(tool, args);
  if(err) print_error("%s: %s\n", args, err);
  assert_null(err);
}

static void _refuses(const char *tool, const char *args)
{
  char *err = _check(tool, args);
  if(!err) print_error("accepted: %s\n", args);
  assert_non_null(err);
  g_free(err);
}

static void test_every_tool_has_a_schema(void **state)
{
  (void)state;
  for(size_t i = 0; i < _n_handlers; i++)
  {
    JsonObject *meta = _tool_meta(_handlers[i].name);
    assert_non_null(meta);
    assert_true(json_object_has_member(meta, "inputSchema"));
  }
}

// a tool that edits the library must not be offered as safe, nor at all by a
// read-only server
static void test_annotations(void **state)
{
  (void)state;
  for(size_t i = 0; i < _n_handlers; i++)
  {
    JsonObject *meta = _tool_meta(_handlers[i].name);
    assert_true(json_object_has_member(meta, "annotations"));
    JsonObject *hints = json_object_get_object_member(meta, "annotations");
    if(_handlers[i].edits_library)
      assert_false(json_object_get_boolean_member(hints, "readOnlyHint"));
  }

  mcp_tools_set_read_only(TRUE);
  JsonNode *list = mcp_tools_list_node();
  mcp_tools_set_read_only(FALSE);
  JsonArray *arr = json_node_get_array(list);
  assert_int_equal(json_array_get_length(arr), 14);
  json_node_unref(list);

  list = mcp_tools_list_node();
  assert_int_equal(json_array_get_length(json_node_get_array(list)), _n_handlers);
  json_node_unref(list);
}

static void test_null_is_left_out(void **state)
{
  (void)state;
  _accepts("render", "{\"input\":{\"imgid\":1},\"history_end\":null,\"stack\":null}");
  // a required argument stays required
  _refuses("get_history", "{\"imgid\":null}");

  JsonNode *node = json_from_string("{\"a\":null,\"b\":[{\"c\":null,\"d\":1}]}", NULL);
  _strip_nulls(node);
  char *out = json_to_string(node, FALSE);
  assert_string_equal(out, "{\"b\":[{\"d\":1}]}");
  g_free(out);
  json_node_unref(node);
}

static void test_wrong_types(void **state)
{
  (void)state;
  _accepts("set_rating", "{\"imgids\":[1,2],\"rating\":5}");
  _refuses("set_rating", "{\"imgids\":[1,2],\"rating\":\"5\"}");
  _refuses("set_rating", "{\"imgids\":[1,\"2\"],\"rating\":5}");
  _refuses("set_rating", "{\"imgids\":[null],\"rating\":5}");
  _refuses("set_rating", "{\"imgids\":[1],\"reject\":\"true\"}");
  _refuses("render", "{\"input\":{\"imgid\":\"1\"}}");
  _refuses("render", "{\"input\":{\"imgid\":1},\"stack\":{\"operation\":\"exposure\"}}");
  _refuses("render", "{\"input\":{\"imgid\":1},\"stack\":[{\"params\":{}}]}");
  _refuses("image_stats", "{\"input\":{\"imgid\":1},"
                          "\"stack\":[{\"operation\":\"exposure\",\"enabled\":1}]}");
}

static void test_unknown_keys(void **state)
{
  (void)state;
  _accepts("render", "{\"input\":{\"imgid\":1},\"stack\":"
                     "[{\"operation\":\"velvia\",\"params\":{\"strength\":80}}]}");
  // encode_params calls it "fields"; a stack entry does not
  _refuses("render", "{\"input\":{\"imgid\":1},\"stack\":"
                     "[{\"operation\":\"velvia\",\"fields\":{\"strength\":80}}]}");
  _refuses("render", "{\"input\":{\"id\":1}}");
  _refuses("list_images", "{\"min_rating\":3}");
}

static void test_closed_without_properties(void **state)
{
  (void)state;
  JsonNode *open = json_from_string("{\"type\":\"object\"}", NULL);
  JsonNode *closed = json_from_string("{\"type\":\"object\","
                                      "\"additionalProperties\":false}", NULL);
  JsonNode *empty = json_from_string("{}", NULL);
  JsonNode *value = json_from_string("{\"a\":1}", NULL);

  assert_null(_check_schema(json_node_get_object(open), value, "t"));
  assert_null(_check_schema(json_node_get_object(closed), empty, "t"));
  char *err = _check_schema(json_node_get_object(closed), value, "t");
  assert_non_null(err);

  g_free(err);
  json_node_unref(value);
  json_node_unref(empty);
  json_node_unref(closed);
  json_node_unref(open);
}

static void test_integers(void **state)
{
  (void)state;
  _accepts("get_history", "{\"imgid\":3.0}");
  _refuses("get_history", "{\"imgid\":3.5}");
  // would wrap around to imgid 1
  _refuses("get_history", "{\"imgid\":4294967297}");
}

int main(int argc, char *argv[])
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_every_tool_has_a_schema),
    cmocka_unit_test(test_annotations),
    cmocka_unit_test(test_null_is_left_out),
    cmocka_unit_test(test_wrong_types),
    cmocka_unit_test(test_unknown_keys),
    cmocka_unit_test(test_closed_without_properties),
    cmocka_unit_test(test_integers),
  };
  return cmocka_run_group_tests(tests, _setup, NULL);
}
