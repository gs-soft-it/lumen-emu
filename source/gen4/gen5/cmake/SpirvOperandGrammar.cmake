# SPDX-License-Identifier: GPL-2.0-only
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(spirv_grammar_dir "${KYTY_THIRD_PARTY_DIR}/SPIRV-Headers/include/spirv/unified1")
set(spirv_grammar_generator "${CMAKE_CURRENT_LIST_DIR}/../tools/GenerateSpirvOperandGrammar.py")
set(spirv_grammar_header "${PROJECT_BINARY_DIR}/lumenSpirvOperandGrammar.inc")
add_custom_command(OUTPUT "${spirv_grammar_header}"
  COMMAND "${Python3_EXECUTABLE}" "${spirv_grammar_generator}"
    "${spirv_grammar_dir}/spirv.core.grammar.json"
    "${spirv_grammar_dir}/extinst.glsl.std.450.grammar.json" "${spirv_grammar_header}"
  DEPENDS "${spirv_grammar_generator}" "${spirv_grammar_dir}/spirv.core.grammar.json"
    "${spirv_grammar_dir}/extinst.glsl.std.450.grammar.json" VERBATIM)
