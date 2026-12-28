# Shared native VM and verifier. Only the optional WebGPU backend needs Dawn.
include(ProofProto)
find_package(Threads REQUIRED)
find_package(GMP REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Boost REQUIRED COMPONENTS log)
find_package(wabt CONFIG REQUIRED)
find_program(EMXX em++ REQUIRED)

add_custom_command(
  OUTPUT edit_distance.wasm
  COMMAND "${EMXX}" -std=c++20 -O2 "-I${PROJECT_SOURCE_DIR}/sdk/cpp/include"
          "${PROJECT_SOURCE_DIR}/sdk/cpp/examples/edit_distance/edit_distance.cpp"
          "${PROJECT_SOURCE_DIR}/sdk/cpp/src/api.cpp" -o edit_distance.wasm
  DEPENDS sdk/cpp/examples/edit_distance/edit_distance.cpp
          sdk/cpp/examples/edit_distance/edit_distance.h sdk/cpp/src/api.cpp
          sdk/cpp/include/ligetron/api.h sdk/cpp/include/ligetron/apidef.h
  VERBATIM)
add_custom_target(batch_wasm DEPENDS edit_distance.wasm)

add_library(batch_field STATIC src/bn254.cpp)
target_include_directories(batch_field PUBLIC include)
target_link_libraries(batch_field PUBLIC GMP::gmpxx)
add_library(batch_edit STATIC src/batch_edit.cpp)
target_link_libraries(batch_edit PUBLIC batch_field OpenSSL::Crypto Boost::log
                                 PRIVATE wabt::wabt)
add_executable(instance_batch src/instance_batch.cpp)
target_link_libraries(instance_batch PRIVATE batch_edit proof_proto Threads::Threads)
add_dependencies(instance_batch batch_wasm)

enable_testing()
add_executable(batch_encoding_test tests/batch_encoding.cpp)
target_link_libraries(batch_encoding_test PRIVATE batch_field)
add_test(NAME batch_encoding COMMAND batch_encoding_test)

add_executable(batch_edit_test tests/batch_edit.cpp)
target_link_libraries(batch_edit_test PRIVATE batch_edit Threads::Threads)
add_dependencies(batch_edit_test batch_wasm)
add_test(NAME batch_edit COMMAND batch_edit_test "${CMAKE_CURRENT_BINARY_DIR}/edit_distance.wasm")

add_executable(batch_protocol_test tests/batch_protocol.cpp)
target_link_libraries(batch_protocol_test PRIVATE batch_edit proof_proto Threads::Threads)
add_dependencies(batch_protocol_test batch_wasm)
add_test(NAME batch_protocol COMMAND batch_protocol_test
  "${CMAKE_CURRENT_BINARY_DIR}/edit_distance.wasm" "${CMAKE_CURRENT_BINARY_DIR}/test_batch.pb")

add_executable(batch_stream_test tests/batch_stream.cpp)
target_link_libraries(batch_stream_test PRIVATE batch_edit proof_proto Threads::Threads)
add_test(NAME batch_stream COMMAND batch_stream_test)
set_tests_properties(batch_stream PROPERTIES TIMEOUT 20)

option(LIGERO_BATCH_WEBGPU "Enable native Dawn acceleration for batch proving" OFF)
if(LIGERO_BATCH_WEBGPU)
  find_package(Dawn CONFIG REQUIRED)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    shader/bigint.wgsl.in shader/bn254fr.wgsl.in shader/batch_butterflies.wgsl
    shader/rv_goldilocks.wgsl shader/rv_butterflies.wgsl shader/rv_radix.wgsl
    shader/batch_sha256.wgsl)
  file(READ shader/bigint.wgsl.in LIGETRON_WGSL_BIGINT_CONTENT)
  file(READ shader/bn254fr.wgsl.in LIGETRON_WGSL_BN254FR_CONTENT)
  # BN254 lazy-reduction butterflies remain specific to edit distance.
  set(NTT_FIELD "${LIGETRON_WGSL_BIGINT_CONTENT}
${LIGETRON_WGSL_BN254FR_CONTENT}
var<private> powmod_table : array<bigint, 32>;")
  file(READ shader/batch_butterflies.wgsl NTT_BUTTERFLIES)
  set(BATCH_NTT_THREADS 128)
  set(BATCH_NTT_TILE 256)
  set(RV_NTT_RADIX "")
  configure_file(shader/batch_ntt.wgsl.in shader/batch_ntt.wgsl @ONLY)
  file(READ shader/rv_goldilocks.wgsl RV_GOLDILOCKS)
  set(NTT_FIELD "${RV_GOLDILOCKS}
alias bigint = Gold;")
  file(READ shader/rv_butterflies.wgsl NTT_BUTTERFLIES)
  file(READ shader/rv_radix.wgsl RV_NTT_RADIX)
  configure_file(shader/batch_ntt.wgsl.in shader/rv_ntt256.wgsl @ONLY)
  set(BATCH_NTT_THREADS 256)
  foreach(BATCH_NTT_TILE 512 1024 2048)
    configure_file(shader/batch_ntt.wgsl.in shader/rv_ntt${BATCH_NTT_TILE}.wgsl @ONLY)
  endforeach()
  configure_file(shader/batch_tests.wgsl.in shader/batch_tests.wgsl @ONLY)
  configure_file(shader/batch_sha256.wgsl shader/batch_sha256.wgsl COPYONLY)
  file(READ shader/batch_sha256.wgsl BATCH_SHA256)
  configure_file(shader/rv_sha256.wgsl.in shader/rv_sha256.wgsl @ONLY)

  add_library(batch_webgpu STATIC src/batch_webgpu.cpp)
  target_compile_definitions(batch_webgpu PRIVATE
    BATCH_SHADER_DIR="${CMAKE_CURRENT_BINARY_DIR}/shader")
  target_link_libraries(batch_webgpu PRIVATE dawn::webgpu_dawn batch_field
    Boost::log OpenSSL::Crypto protobuf::libprotobuf)
  target_include_directories(batch_webgpu PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
  add_dependencies(batch_webgpu proof_proto)
  target_link_libraries(instance_batch PRIVATE batch_webgpu)
  target_compile_definitions(instance_batch PRIVATE LIGERO_BATCH_WEBGPU)

  add_executable(batch_webgpu_test tests/batch_webgpu.cpp)
  target_link_libraries(batch_webgpu_test PRIVATE batch_webgpu batch_edit proof_proto Threads::Threads)
  add_test(NAME batch_webgpu COMMAND batch_webgpu_test)
  add_test(NAME batch_webgpu_proof COMMAND instance_batch prove --stage1 webgpu
    --instances 3 --workers 2 --packing 32768 --proof test_batch_webgpu.pb)
  add_test(NAME batch_webgpu_resident_proof COMMAND instance_batch prove --stage1 webgpu
    --stage2 webgpu --witness-cache device --instances 3 --workers 2 --packing 32768
    --proof test_batch_resident.pb)
  add_test(NAME batch_webgpu_regenerate COMMAND instance_batch prove --stage2 webgpu
    --witness-cache regenerate --instances 17 --workers 3 --packing 32768 --proof test_batch_regen.pb)
  add_test(NAME batch_webgpu_seven_rows COMMAND instance_batch prove --stage2 webgpu
    --instances 3 --workers 2 --packing 16384 --proof test_batch_seven_rows.pb)
endif()

# Independent RV32IM protocol over Goldilocks, sharing the digest utilities.
add_library(rv_field STATIC src/rv_field.cpp src/rv_team.cpp)
target_link_libraries(rv_field PUBLIC batch_field)
add_library(rv_machine STATIC src/rv_machine.cpp)
target_include_directories(rv_machine PUBLIC include)
add_library(rv_circuit STATIC src/rv_circuit.cpp)
target_link_libraries(rv_circuit PUBLIC rv_field rv_machine)
add_executable(rv_field_test tests/rv_field.cpp)
target_link_libraries(rv_field_test PRIVATE rv_field Threads::Threads)
add_test(NAME rv_field COMMAND rv_field_test)
add_executable(rv_team_test tests/rv_team.cpp)
target_link_libraries(rv_team_test PRIVATE rv_field Threads::Threads)
add_test(NAME rv_team COMMAND rv_team_test)

if(LIGERO_BATCH_WEBGPU)
  configure_file(shader/rv_tests.wgsl.in shader/rv_tests.wgsl @ONLY)
  add_library(rv_gpu STATIC src/rv_gpu.cpp)
  target_compile_definitions(rv_gpu PRIVATE
    BATCH_SHADER_DIR="${CMAKE_CURRENT_BINARY_DIR}/shader")
  target_link_libraries(rv_gpu PUBLIC rv_field proof_proto Boost::log OpenSSL::Crypto
    Threads::Threads PRIVATE dawn::webgpu_dawn)
  add_executable(rv_gpu_test tests/rv_gpu.cpp)
  target_link_libraries(rv_gpu_test PRIVATE rv_gpu)
  add_test(NAME rv_gpu COMMAND rv_gpu_test)
endif()
add_library(rv_trace STATIC src/rv_trace.cpp src/rv_isa.cpp)
target_link_libraries(rv_trace PUBLIC rv_circuit Threads::Threads)
add_executable(rv_counts benchmarks/rv_counts.cpp)
target_link_libraries(rv_counts PRIVATE rv_trace)
add_test(NAME rv_counts COMMAND rv_counts --steps 10000000 --block 3444 --packing 131072 --limb 8)
set_tests_properties(rv_counts PROPERTIES PASS_REGULAR_EXPRESSION "fields.:3940679408")
add_test(NAME rv_counts_wide COMMAND rv_counts --steps 10000000 --block 3964 --packing 131072 --limb 8 --range-limb 13)
set_tests_properties(rv_counts_wide PROPERTIES PASS_REGULAR_EXPRESSION "gap_ranges_per_slot.:8")
add_library(rv_protocol STATIC src/rv_protocol.cpp)
target_link_libraries(rv_protocol PUBLIC rv_trace proof_proto Boost::log OpenSSL::Crypto)
if(LIGERO_BATCH_WEBGPU)
  target_compile_definitions(rv_protocol PRIVATE LIGERO_BATCH_WEBGPU)
  target_link_libraries(rv_protocol PRIVATE rv_gpu)
endif()
foreach(component machine isa trace)
  add_executable(rv_${component}_test tests/rv_${component}.cpp)
  target_link_libraries(rv_${component}_test PRIVATE rv_trace)
  add_test(NAME rv_${component} COMMAND rv_${component}_test)
endforeach()
add_executable(rv_logup_test tests/rv_logup.cpp)
target_link_libraries(rv_logup_test PRIVATE rv_protocol)
add_test(NAME rv_logup_prove COMMAND rv_logup_test prove logup.rv)
add_test(NAME rv_logup_verify COMMAND rv_logup_test verify logup.rv)
set_tests_properties(rv_logup_verify PROPERTIES DEPENDS rv_logup_prove)
add_test(NAME rv_logup_reject COMMAND rv_logup_test reject invalid-logup.rv)
add_executable(riscv_batch src/riscv_batch.cpp)
target_link_libraries(riscv_batch PRIVATE rv_protocol)
add_executable(rv_coverage_test tests/rv_coverage.cpp)
target_link_libraries(rv_coverage_test PRIVATE rv_protocol)
add_test(NAME rv_coverage_prove COMMAND rv_coverage_test prove coverage.rv)
add_test(NAME rv_coverage_verify COMMAND rv_coverage_test verify coverage.rv)
set_tests_properties(rv_coverage_verify PROPERTIES DEPENDS rv_coverage_prove)
set(guest_args --elf loop.elf --io loop.txt --steps 35)
set(proof_args ${guest_args} --block 16 --packing 1024 --limb 4 --proof loop.rv)
add_test(NAME rv_fixture COMMAND riscv_batch fixture ${guest_args})
add_test(NAME rv_loop_prove COMMAND riscv_batch prove ${proof_args})
add_test(NAME rv_loop_verify COMMAND riscv_batch verify ${proof_args})
set_tests_properties(rv_loop_prove PROPERTIES DEPENDS rv_fixture)
set_tests_properties(rv_loop_verify PROPERTIES DEPENDS rv_loop_prove)
set(wide_args ${guest_args} --block 16 --packing 1024 --limb 4 --range-limb 13 --proof wide.rv)
add_test(NAME rv_wide_prove COMMAND riscv_batch prove ${wide_args})
add_test(NAME rv_wide_verify COMMAND riscv_batch verify ${wide_args})
add_test(NAME rv_wide_mismatch COMMAND riscv_batch verify ${guest_args} --block 16 --packing 1024 --limb 4 --proof wide.rv)
set_tests_properties(rv_wide_prove PROPERTIES DEPENDS rv_fixture)
set_tests_properties(rv_wide_verify PROPERTIES DEPENDS rv_wide_prove)
set_tests_properties(rv_wide_mismatch PROPERTIES DEPENDS rv_wide_verify WILL_FAIL TRUE)
add_executable(rv_replay_test tests/rv_replay.cpp)
target_link_libraries(rv_replay_test PRIVATE rv_protocol)
if(LIGERO_BATCH_WEBGPU)
  add_test(NAME rv_ntt_default COMMAND riscv_batch prove ${guest_args} --block 16 --packing 4096
           --limb 4 --backend webgpu --proof loop-ntt-default.rv)
  set_tests_properties(rv_ntt_default PROPERTIES DEPENDS rv_fixture
      PASS_REGULAR_EXPRESSION "ntt=r8-t2048 ntt_dispatches=4 opening_prefix=3.*verified=1")
  add_test(NAME rv_replay COMMAND rv_replay_test webgpu replay.rv)
else()
  add_test(NAME rv_replay COMMAND rv_replay_test cpu replay.rv)
endif()
add_test(NAME rv_replay_verify COMMAND rv_replay_test verify replay.rv)
set_tests_properties(rv_replay_verify PROPERTIES DEPENDS rv_replay)
add_executable(rv_adversarial_test tests/rv_adversarial.cpp)
target_link_libraries(rv_adversarial_test PRIVATE rv_protocol)
add_test(NAME rv_adversarial COMMAND rv_adversarial_test invalid-trace.rv)
