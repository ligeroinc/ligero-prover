add_library(proof_proto OBJECT)
target_link_libraries(proof_proto PUBLIC protobuf::libprotobuf)
target_include_directories(proof_proto PUBLIC ${CMAKE_CURRENT_BINARY_DIR})
protobuf_generate(
  APPEND_PATH
  TARGET proof_proto
  PROTOS
    ${CMAKE_CURRENT_SOURCE_DIR}/proto/common.proto
    ${CMAKE_CURRENT_SOURCE_DIR}/proto/ligero_proof.proto
  IMPORT_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/proto
    ${Protobuf_INCLUDE_DIRS}
  PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR})
