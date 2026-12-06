# Offline evaluation runner. It reuses the RAG implementation without the
# viewer or UI and writes run_trace/v1 JSONL.
add_executable(rag_eval_runner
    main.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/chat/ChatProvider.h
    ${CMAKE_SOURCE_DIR}/app/rag/chat/ContextAssembler.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/chat/OllamaChatProvider.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/eval/RunTrace.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/extract/PdfChunker.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/extract/PdfTextExtractor.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/index/DocumentStructureGraph.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/index/RagIndexStore.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/retrieve/EvidenceExpander.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/retrieve/HybridRetriever.cpp
    ${CMAKE_SOURCE_DIR}/app/rag/retrieve/LexicalRetriever.cpp
)

find_package(Git QUIET)
set(build_revision "${CMAKE_CURRENT_BINARY_DIR}/EvalBuildRevision.h")
add_custom_target(rag_eval_build_revision
    COMMAND ${CMAKE_COMMAND}
        "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DOUTPUT_FILE=${build_revision}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/BuildRevision.cmake"
    BYPRODUCTS "${build_revision}"
    VERBATIM
)
add_dependencies(rag_eval_runner rag_eval_build_revision)

target_include_directories(rag_eval_runner PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/app
)

target_link_libraries(rag_eval_runner PRIVATE
    Qt6::Concurrent
    Qt6::Core
    Qt6::Network
    Qt6::Sql
    PkgConfig::POPPLER_QT6
)

set_target_properties(rag_eval_runner PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)
