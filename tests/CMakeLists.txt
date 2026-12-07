# Tests CMakeLists.txt

cmake_minimum_required(VERSION 3.16)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Test Network Concurrent Sql)
find_package(spdlog REQUIRED)
find_package(PkgConfig REQUIRED)

enable_testing()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

set(COMMON_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/../app
    ${Qt6Core_INCLUDE_DIRS}
    ${Qt6Widgets_INCLUDE_DIRS}
    ${Qt6Test_INCLUDE_DIRS}
)

set(COMMON_DEFINITIONS
    ${Qt6Core_DEFINITIONS}
    ${Qt6Widgets_DEFINITIONS}
    ${Qt6Test_DEFINITIONS}
)

# ---------------------------------------------------------------------------
# Unit test helper  —  lightweight, no viewer/poppler dependency by default
# ---------------------------------------------------------------------------
function(create_unit_test TEST_NAME TEST_SOURCE)
    add_executable(${TEST_NAME} ${TEST_SOURCE})
    target_include_directories(${TEST_NAME} PRIVATE ${COMMON_INCLUDE_DIRS})
    target_link_libraries(${TEST_NAME} PRIVATE
        Qt6::Core Qt6::Widgets Qt6::Test PkgConfig::POPPLER_QT6)
    target_compile_definitions(${TEST_NAME} PRIVATE ${COMMON_DEFINITIONS})
    set_target_properties(${TEST_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests/unit)
    add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
    set_tests_properties(${TEST_NAME} PROPERTIES
        TIMEOUT 30
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endfunction()

# ---------------------------------------------------------------------------
# Integration test helper  —  links full viewer stack (widgets, poppler, …)
# ---------------------------------------------------------------------------
function(create_integration_test TEST_NAME TEST_SOURCE)
    add_executable(${TEST_NAME} ${TEST_SOURCE})
    target_include_directories(${TEST_NAME} PRIVATE ${COMMON_INCLUDE_DIRS})
    target_link_libraries(${TEST_NAME} PRIVATE
        Qt6::Core Qt6::Widgets Qt6::Test Qt6::Network Qt6::Concurrent
        PkgConfig::POPPLER_QT6
        spdlog::spdlog)
    target_compile_definitions(${TEST_NAME} PRIVATE ${COMMON_DEFINITIONS})
    target_sources(${TEST_NAME} PRIVATE
        ../app/ui/viewer/PDFViewer.cpp
        ../app/ui/viewer/PDFOutlineWidget.cpp
        ../app/ui/viewer/PDFRenderCache.cpp
        ../app/ui/viewer/PDFAnimations.cpp
        ../app/ui/viewer/PDFPrerenderer.cpp
        ../app/managers/ShortcutManager.cpp
        ../app/ui/continuous/PDFContinuousLayout.cpp
        ../app/ui/continuous/PDFContinuousBlueprint.cpp
        ../app/ui/continuous/PDFContinuousCoordinateMapper.cpp
        ../app/ui/continuous/PDFContinuousCanvas.cpp
        ../app/ui/continuous/PDFContinuousImageCache.cpp
        ../app/ui/continuous/PDFContinuousRenderScheduler.cpp
        ../app/model/AnnotationModel.cpp
        ../app/controller/SearchController.cpp
        ../app/controller/ZoomController.cpp
        ../app/ui/page/PDFPageWidget.cpp
        ../app/model/DocumentModel.cpp
        ../app/model/SearchModel.cpp
        ../app/model/PDFOutlineModel.cpp
        ../app/model/AsyncDocumentLoader.cpp
        ../app/managers/StyleManager.cpp
        ../app/ui/widgets/SearchWidget.cpp
        ../app/utils/PDFPageCoordinateTransform.cpp
        ../app/utils/Logger.cpp
        ../app/utils/QtSpdlogBridge.cpp
        ../app/utils/LoggingManager.cpp
        ../app/utils/LoggingMacros.cpp
        ../app/utils/LoggingConfig.cpp
    )
    set_target_properties(${TEST_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests/integration)
    if(NOT ARGV2 STREQUAL "NO_REGISTER")
        add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
        set_tests_properties(${TEST_NAME} PROPERTIES
            TIMEOUT 120
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endif()
endfunction()

# ===== Unit Tests =====
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_pdf_render_cache.cpp)
    create_unit_test(test_pdf_render_cache
        unit/test_pdf_render_cache.cpp)
    target_sources(test_pdf_render_cache PRIVATE
        ../app/ui/viewer/PDFRenderCache.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_zoom_controller.cpp)
    create_unit_test(test_zoom_controller
        unit/test_zoom_controller.cpp)
    target_sources(test_zoom_controller PRIVATE
        ../app/controller/ZoomController.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_search_controller.cpp)
    create_unit_test(test_search_controller
        unit/test_search_controller.cpp)
    target_sources(test_search_controller PRIVATE
        ../app/controller/SearchController.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_shortcut_manager.cpp)
    create_unit_test(test_shortcut_manager
        unit/test_shortcut_manager.cpp)
    target_sources(test_shortcut_manager PRIVATE
        ../app/managers/ShortcutManager.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_style_manager.cpp)
    add_executable(test_style_manager
        unit/test_style_manager.cpp)
    target_include_directories(test_style_manager PRIVATE ${COMMON_INCLUDE_DIRS})
    target_link_libraries(test_style_manager PRIVATE
        Qt6::Core Qt6::Widgets Qt6::Test spdlog::spdlog)
    target_compile_definitions(test_style_manager PRIVATE ${COMMON_DEFINITIONS})
    target_sources(test_style_manager PRIVATE
        ../app/managers/StyleManager.cpp
        ../app/utils/Logger.cpp)
    set_target_properties(test_style_manager PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests/unit)
    add_test(NAME test_style_manager COMMAND test_style_manager)
    set_tests_properties(test_style_manager PROPERTIES
        TIMEOUT 30
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_logger.cpp)
    add_executable(test_logger
        unit/test_logger.cpp)
    target_include_directories(test_logger PRIVATE ${COMMON_INCLUDE_DIRS})
    target_link_libraries(test_logger PRIVATE
        Qt6::Core Qt6::Widgets Qt6::Test spdlog::spdlog)
    target_compile_definitions(test_logger PRIVATE ${COMMON_DEFINITIONS})
    target_sources(test_logger PRIVATE
        ../app/utils/Logger.cpp)
    set_target_properties(test_logger PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests/unit)
    add_test(NAME test_logger COMMAND test_logger)
    set_tests_properties(test_logger PROPERTIES
        TIMEOUT 30
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_thumbnail_priority.cpp)
    create_unit_test(test_thumbnail_priority
        unit/test_thumbnail_priority.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_thumbnail_list_copy.cpp)
    create_unit_test(test_thumbnail_list_copy
        unit/test_thumbnail_list_copy.cpp)
    target_sources(test_thumbnail_list_copy PRIVATE
        ../app/delegate/ThumbnailDelegate.cpp
        ../app/managers/StyleManager.cpp
        ../app/model/ThumbnailModel.cpp
        ../app/ui/thumbnail/ThumbnailGenerator.cpp
        ../app/ui/thumbnail/ThumbnailListView.cpp
        ../app/utils/Logger.cpp
        ../app/utils/LoggingConfig.cpp
        ../app/utils/LoggingMacros.cpp
        ../app/utils/LoggingManager.cpp
        ../app/utils/QtSpdlogBridge.cpp)
    target_link_libraries(test_thumbnail_list_copy PRIVATE
        Qt6::Concurrent Qt6::Gui spdlog::spdlog)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_ask_pdf_model_combo.cpp)
    create_unit_test(test_ask_pdf_model_combo
        unit/test_ask_pdf_model_combo.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_reading_progress_manager.cpp)
    create_unit_test(test_reading_progress_manager
        unit/test_reading_progress_manager.cpp)
    target_sources(test_reading_progress_manager PRIVATE
        ../app/managers/ReadingProgressManager.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_bookmark_model.cpp)
    create_unit_test(test_bookmark_model
        unit/test_bookmark_model.cpp)
    target_sources(test_bookmark_model PRIVATE
        ../app/model/BookmarkModel.cpp)
    set_tests_properties(test_bookmark_model PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;HOME=/tmp/sast-readium-test")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_annotation_model.cpp)
    create_unit_test(test_annotation_model
        unit/test_annotation_model.cpp)
    target_sources(test_annotation_model PRIVATE
        ../app/model/AnnotationModel.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_recent_pdf_thumbnail_provider.cpp)
    add_executable(test_recent_pdf_thumbnail_provider
        unit/test_recent_pdf_thumbnail_provider.cpp)
    target_include_directories(test_recent_pdf_thumbnail_provider PRIVATE
        ${COMMON_INCLUDE_DIRS})
    target_link_libraries(test_recent_pdf_thumbnail_provider PRIVATE
        Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test Qt6::Concurrent
        PkgConfig::POPPLER_QT6 spdlog::spdlog)
    target_compile_definitions(test_recent_pdf_thumbnail_provider PRIVATE
        ${COMMON_DEFINITIONS})
    target_sources(test_recent_pdf_thumbnail_provider PRIVATE
        ../app/ui/thumbnail/RecentPdfThumbnailProvider.cpp
        ../app/utils/Logger.cpp)
    set_target_properties(test_recent_pdf_thumbnail_provider PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests/unit)
    add_test(NAME test_recent_pdf_thumbnail_provider
        COMMAND test_recent_pdf_thumbnail_provider)
    set_tests_properties(test_recent_pdf_thumbnail_provider PROPERTIES
        TIMEOUT 30
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_pdf_continuous_blueprint.cpp)
    create_unit_test(test_pdf_continuous_blueprint
        unit/test_pdf_continuous_blueprint.cpp)
    target_sources(test_pdf_continuous_blueprint PRIVATE
        ../app/ui/continuous/PDFContinuousLayout.cpp
        ../app/ui/continuous/PDFContinuousBlueprint.cpp
        ../app/utils/PDFPageCoordinateTransform.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_pdf_continuous_coordinate_mapper.cpp)
    create_unit_test(test_pdf_continuous_coordinate_mapper
        unit/test_pdf_continuous_coordinate_mapper.cpp)
    target_sources(test_pdf_continuous_coordinate_mapper PRIVATE
        ../app/ui/continuous/PDFContinuousLayout.cpp
        ../app/ui/continuous/PDFContinuousBlueprint.cpp
        ../app/ui/continuous/PDFContinuousCoordinateMapper.cpp
        ../app/utils/PDFPageCoordinateTransform.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_pdf_page_coordinate_transform.cpp)
    create_unit_test(test_pdf_page_coordinate_transform
        unit/test_pdf_page_coordinate_transform.cpp)
    target_sources(test_pdf_page_coordinate_transform PRIVATE
        ../app/utils/PDFPageCoordinateTransform.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_pdf_continuous_render_scheduler.cpp)
    create_unit_test(test_pdf_continuous_render_scheduler
        unit/test_pdf_continuous_render_scheduler.cpp)
    target_sources(test_pdf_continuous_render_scheduler PRIVATE
        ../app/ui/continuous/PDFContinuousRenderScheduler.cpp
        ../app/ui/continuous/PDFContinuousImageCache.cpp
        ../app/utils/Logger.cpp)
    target_link_libraries(test_pdf_continuous_render_scheduler PRIVATE
        Qt6::Concurrent spdlog::spdlog)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_pdf_continuous_image_cache.cpp)
    create_unit_test(test_pdf_continuous_image_cache
        unit/test_pdf_continuous_image_cache.cpp)
    target_sources(test_pdf_continuous_image_cache PRIVATE
        ../app/ui/continuous/PDFContinuousImageCache.cpp)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/rag_eval/rag_eval.cpp)
    add_executable(rag_eval rag_eval/rag_eval.cpp)
    target_include_directories(rag_eval PRIVATE ${COMMON_INCLUDE_DIRS})
    target_link_libraries(rag_eval PRIVATE
        Qt6::Core Qt6::Widgets Qt6::Network Qt6::Concurrent Qt6::Sql
        PkgConfig::POPPLER_QT6 spdlog::spdlog)
    target_compile_definitions(rag_eval PRIVATE ${COMMON_DEFINITIONS})
    target_sources(rag_eval PRIVATE
        ../app/rag/chat/ChatProvider.h
        ../app/rag/chat/ContextAssembler.cpp
        ../app/rag/chat/OllamaChatProvider.cpp
        ../app/rag/config/RagSettings.cpp
        ../app/rag/embedding/EmbeddingIdentityResolver.cpp
        ../app/rag/embedding/OllamaEmbeddingProvider.cpp
        ../app/rag/extract/PdfChunker.cpp
        ../app/rag/extract/PdfTextExtractor.cpp
        ../app/rag/index/DocumentStructureGraph.cpp
        ../app/rag/index/RagIndexStore.cpp
        ../app/rag/retrieve/EvidenceExpander.cpp
        ../app/rag/retrieve/HybridRetriever.cpp
        ../app/rag/retrieve/LexicalRetriever.cpp)
    set_target_properties(rag_eval PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND EXISTS ${CMAKE_SOURCE_DIR}/scripts/rag_eval/validate_annotations.py)
    add_test(NAME rag_eval_annotations_contract
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/rag_eval/validate_annotations.py
            --corpus ${CMAKE_SOURCE_DIR}/tests/rag_eval/corpus.json
            --annotations ${CMAKE_SOURCE_DIR}/tests/rag_eval/annotations.json
            --schema ${CMAKE_SOURCE_DIR}/tests/rag_eval/annotations.schema.json
            --corpus-dir ${CMAKE_SOURCE_DIR}/tests/rag_eval/corpus)
    add_test(NAME rag_eval_annotations_v3_contract
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/rag_eval/validate_annotations.py
            --corpus ${CMAKE_SOURCE_DIR}/tests/rag_eval/corpus-v3.json
            --annotations ${CMAKE_SOURCE_DIR}/tests/rag_eval/annotations-v3.json
            --schema ${CMAKE_SOURCE_DIR}/tests/rag_eval/annotations.schema.json
            --corpus-dir ${CMAKE_SOURCE_DIR}/tests/rag_eval/corpus)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_rag_p0.cpp)
    create_unit_test(test_rag_p0
        unit/test_rag_p0.cpp)
    target_sources(test_rag_p0 PRIVATE
        ../app/rag/extract/PdfTextExtractor.cpp
        ../app/rag/extract/PdfChunker.cpp
        ../app/rag/index/DocumentStructureGraph.cpp
        ../app/rag/index/RagIndexStore.cpp)
    target_link_libraries(test_rag_p0 PRIVATE Qt6::Sql)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/rag_build_crash_helper.cpp)
    add_executable(rag_build_crash_helper
        unit/rag_build_crash_helper.cpp)
    target_include_directories(rag_build_crash_helper PRIVATE
        ${COMMON_INCLUDE_DIRS})
    target_link_libraries(rag_build_crash_helper PRIVATE
        Qt6::Core Qt6::Sql)
    target_compile_definitions(rag_build_crash_helper PRIVATE
        ${COMMON_DEFINITIONS})
    target_sources(rag_build_crash_helper PRIVATE
        ../app/rag/index/DocumentStructureGraph.cpp
        ../app/rag/index/RagIndexStore.cpp)
    set_target_properties(rag_build_crash_helper PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests/unit)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_rag_p1.cpp)
    create_unit_test(test_rag_p1
        unit/test_rag_p1.cpp)
    target_sources(test_rag_p1 PRIVATE
        ../app/rag/extract/PdfChunker.cpp
        ../app/rag/index/DocumentStructureGraph.cpp
        ../app/rag/index/RagIndexStore.cpp
        ../app/rag/retrieve/LexicalRetriever.cpp)
    target_link_libraries(test_rag_p1 PRIVATE Qt6::Concurrent Qt6::Sql)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_rag_p2.cpp)
    create_unit_test(test_rag_p2 unit/test_rag_p2.cpp)
    target_sources(test_rag_p2 PRIVATE
        ../app/rag/chat/CitationDiagnostics.cpp
        ../app/rag/index/DocumentStructureGraph.cpp
        ../app/rag/index/RagIndexStore.cpp
        ../app/rag/retrieve/EvidenceExpander.cpp
        ../app/rag/retrieve/HybridRetriever.cpp)
    target_link_libraries(test_rag_p2 PRIVATE Qt6::Sql)
endif()

create_unit_test(test_rag_p3 unit/test_rag_p3.cpp)
target_sources(test_rag_p3 PRIVATE
    ../app/rag/chat/ChatProvider.h
    ../app/rag/chat/ContextAssembler.cpp
    ../app/rag/chat/OllamaChatProvider.cpp
    ../app/rag/embedding/OllamaEmbeddingProvider.cpp
    ../app/rag/controller/RagConversationModel.cpp
    ../app/rag/controller/RagConversationModel.h
    ../app/rag/ui/AskPdfConversationView.cpp
    ../app/rag/ui/AskPdfConversationView.h
    ../app/rag/ui/AskPdfProgress.cpp
    ../app/rag/ui/AskPdfProgress.h
    ../app/rag/ui/AskPdfState.cpp
    ../app/rag/ui/AskPdfState.h
    ../app/rag/ui/AskPdfTurnCard.cpp
    ../app/rag/ui/AskPdfTurnCard.h
    ../app/rag/ui/AskPdfWidget.cpp
    ../app/rag/ui/AskPdfWidget.h)
target_link_libraries(test_rag_p3 PRIVATE Qt6::Network Qt6::Concurrent)

create_unit_test(test_rag_evidence_baseline unit/test_rag_evidence_baseline.cpp)
target_sources(test_rag_evidence_baseline PRIVATE
    ../app/rag/extract/PdfChunker.cpp
    ../app/rag/index/DocumentStructureGraph.cpp
        ../app/rag/index/RagIndexStore.cpp
    ../app/rag/retrieve/EvidenceExpander.cpp
    ../app/rag/retrieve/HybridRetriever.cpp
    ../app/rag/chat/ContextAssembler.cpp)
target_link_libraries(test_rag_evidence_baseline PRIVATE Qt6::Sql)

create_unit_test(test_rag_trace unit/test_rag_trace.cpp)
target_sources(test_rag_trace PRIVATE
    ../app/rag/chat/ContextAssembler.cpp
    ../app/rag/eval/RunTrace.cpp)

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME test_rag_eval_round_trip
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/test_rag_eval_round_trip.py"
            "$<TARGET_FILE:rag_eval_runner>")
endif()

create_unit_test(test_ollama_embedding unit/test_ollama_embedding.cpp)
target_sources(test_ollama_embedding PRIVATE
    ../app/rag/embedding/OllamaEmbeddingProvider.cpp)
target_link_libraries(test_ollama_embedding PRIVATE Qt6::Network)

create_unit_test(test_chat_budget unit/test_chat_budget.cpp)
target_sources(test_chat_budget PRIVATE
    ../app/rag/chat/ContextAssembler.cpp)


if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_rag_settings.cpp)
    create_unit_test(test_rag_settings
        unit/test_rag_settings.cpp)
    target_sources(test_rag_settings PRIVATE
        ../app/rag/config/RagSettings.cpp)
    target_link_libraries(test_rag_settings PRIVATE Qt6::Network)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_embedding_identity.cpp)
    create_unit_test(test_embedding_identity
        unit/test_embedding_identity.cpp)
    target_sources(test_embedding_identity PRIVATE
        ../app/rag/config/RagSettings.cpp
        ../app/rag/embedding/EmbeddingIdentityResolver.cpp)
    target_link_libraries(test_embedding_identity PRIVATE Qt6::Network)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_ollama_probe.cpp)
    create_unit_test(test_ollama_probe
        unit/test_ollama_probe.cpp)
    target_sources(test_ollama_probe PRIVATE
        ../app/rag/config/RagSettings.cpp
        ../app/rag/probe/OllamaProbe.cpp)
    target_link_libraries(test_ollama_probe PRIVATE Qt6::Network)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_rag_coordinator.cpp)
    create_unit_test(test_rag_coordinator
        unit/test_rag_coordinator.cpp)
    target_sources(test_rag_coordinator PRIVATE
        ../app/model/DocumentModel.cpp
        ../app/model/AsyncDocumentLoader.cpp
        ../app/rag/config/RagSettings.cpp
        ../app/rag/controller/RagConversationModel.cpp
        ../app/rag/controller/RagDocumentCoordinator.cpp
        ../app/rag/conversation/RagConversationStore.cpp
        ../app/rag/domain/RagConversation.cpp
        ../app/rag/extract/PdfTextExtractor.cpp
        ../app/rag/extract/PdfChunker.cpp
        ../app/rag/index/DocumentStructureGraph.cpp
        ../app/rag/index/RagIndexStore.cpp
        ../app/rag/retrieve/EvidenceExpander.cpp
        ../app/rag/retrieve/LexicalRetriever.cpp
        ../app/rag/retrieve/HybridRetriever.cpp
        ../app/rag/embedding/EmbeddingIdentityResolver.cpp
        ../app/rag/embedding/OllamaEmbeddingProvider.cpp
        ../app/rag/probe/OllamaProbe.cpp
        ../app/rag/chat/ChatProvider.h
        ../app/rag/chat/CitationDiagnostics.cpp
        ../app/rag/chat/ContextAssembler.cpp
        ../app/rag/chat/OllamaChatProvider.cpp
        ../app/utils/Logger.cpp)
    target_link_libraries(test_rag_coordinator PRIVATE
        Qt6::Concurrent Qt6::Network Qt6::Sql spdlog::spdlog)
    set_tests_properties(test_rag_coordinator PROPERTIES TIMEOUT 90)
endif()

create_unit_test(test_rag_graph_links unit/test_rag_graph_links.cpp)
target_sources(test_rag_graph_links PRIVATE
    ../app/rag/index/RagIndexStore.cpp
    ../app/rag/index/DocumentStructureGraph.cpp
    ../app/rag/retrieve/EvidenceExpander.cpp)
target_link_libraries(test_rag_graph_links PRIVATE Qt6::Sql Qt6::Concurrent)

create_unit_test(test_rag_gating unit/test_rag_gating.cpp)
target_sources(test_rag_gating PRIVATE
    ../app/rag/retrieve/RetrievalGating.cpp
    ../app/rag/retrieve/QueryRewrite.cpp
    ../app/rag/retrieve/HybridRetriever.cpp
    ../app/rag/index/RagIndexStore.cpp
    ../app/rag/index/DocumentStructureGraph.cpp)
target_link_libraries(test_rag_gating PRIVATE Qt6::Sql Qt6::Network)

create_unit_test(test_rag_gating_eval unit/test_rag_gating_eval.cpp)
target_sources(test_rag_gating_eval PRIVATE
    ../app/rag/embedding/OllamaEmbeddingProvider.cpp
    ../app/rag/extract/PdfChunker.cpp
    ../app/rag/index/DocumentStructureGraph.cpp
    ../app/rag/index/RagIndexStore.cpp
    ../app/rag/retrieve/HybridRetriever.cpp
    ../app/rag/retrieve/RetrievalGating.cpp)
target_link_libraries(test_rag_gating_eval PRIVATE Qt6::Sql Qt6::Network)
set_tests_properties(test_rag_gating_eval PROPERTIES TIMEOUT 120)

create_unit_test(test_rag_chat_contracts unit/test_rag_chat_contracts.cpp)
target_sources(test_rag_chat_contracts PRIVATE
    ../app/rag/chat/ChatProvider.h
    ../app/rag/chat/ContextAssembler.cpp
    ../app/rag/chat/OllamaChatProvider.cpp
    ../app/rag/chat/PageImageRenderer.cpp
    ../app/rag/embedding/OllamaEmbeddingProvider.cpp)
target_link_libraries(test_rag_chat_contracts PRIVATE Qt6::Network Qt6::Concurrent)

# Real-PDF evaluation. The test skips unless READIUM_RAG_REAL_PDF names a
# document, so the default ctest run does not need Ollama or a corpus.
create_unit_test(test_rag_real_eval unit/test_rag_real_eval.cpp)
target_sources(test_rag_real_eval PRIVATE
    ../app/model/DocumentModel.cpp
    ../app/model/AsyncDocumentLoader.cpp
    ../app/rag/config/RagSettings.cpp
    ../app/rag/controller/RagConversationModel.cpp
    ../app/rag/controller/RagDocumentCoordinator.cpp
    ../app/rag/conversation/RagConversationStore.cpp
    ../app/rag/domain/RagConversation.cpp
    ../app/rag/extract/PdfTextExtractor.cpp
    ../app/rag/extract/PdfChunker.cpp
    ../app/rag/index/DocumentStructureGraph.cpp
    ../app/rag/index/RagIndexStore.cpp
    ../app/rag/retrieve/EvidenceExpander.cpp
    ../app/rag/retrieve/LexicalRetriever.cpp
    ../app/rag/retrieve/HybridRetriever.cpp
    ../app/rag/retrieve/QueryRewrite.cpp
    ../app/rag/retrieve/RetrievalGating.cpp
    ../app/rag/embedding/EmbeddingIdentityResolver.cpp
    ../app/rag/embedding/OllamaEmbeddingProvider.cpp
    ../app/rag/probe/OllamaProbe.cpp
    ../app/rag/chat/ChatProvider.h
    ../app/rag/chat/CitationDiagnostics.cpp
    ../app/rag/chat/ContextAssembler.cpp
    ../app/rag/chat/OllamaChatProvider.cpp
    ../app/rag/chat/PageImageRenderer.cpp
    ../app/utils/Logger.cpp)
target_link_libraries(test_rag_real_eval PRIVATE
    Qt6::Concurrent Qt6::Network Qt6::Sql spdlog::spdlog)
set_tests_properties(test_rag_real_eval PROPERTIES
    TIMEOUT 1800
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QTEST_FUNCTION_TIMEOUT=1500000")

foreach(rag_target test_rag_coordinator test_rag_evidence_baseline)
    target_sources(${rag_target} PRIVATE
        ../app/rag/retrieve/RetrievalGating.cpp
        ../app/rag/retrieve/QueryRewrite.cpp)
    target_link_libraries(${rag_target} PRIVATE Qt6::Network)
endforeach()
target_sources(test_rag_coordinator PRIVATE ../app/rag/chat/PageImageRenderer.cpp)

# ===== Integration Tests =====
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/integration/test_pdf_viewer.cpp)
    create_integration_test(test_pdf_viewer
        integration/test_pdf_viewer.cpp)
endif()

create_integration_test(test_ask_pdf_workflow
    integration/test_ask_pdf_workflow.cpp)
target_sources(test_ask_pdf_workflow PRIVATE
    ../app/rag/config/RagSettings.cpp
    ../app/rag/controller/RagConversationModel.cpp
    ../app/rag/controller/RagDocumentCoordinator.cpp
    ../app/rag/conversation/RagConversationStore.cpp
    ../app/rag/domain/RagConversation.cpp
    ../app/rag/extract/PdfTextExtractor.cpp
    ../app/rag/extract/PdfChunker.cpp
    ../app/rag/index/DocumentStructureGraph.cpp
    ../app/rag/index/RagIndexStore.cpp
    ../app/rag/retrieve/EvidenceExpander.cpp
    ../app/rag/retrieve/LexicalRetriever.cpp
    ../app/rag/retrieve/HybridRetriever.cpp
    ../app/rag/retrieve/QueryRewrite.cpp
    ../app/rag/retrieve/RetrievalGating.cpp
    ../app/rag/embedding/EmbeddingIdentityResolver.cpp
    ../app/rag/embedding/OllamaEmbeddingProvider.cpp
    ../app/rag/probe/OllamaProbe.cpp
    ../app/rag/chat/ChatProvider.h
    ../app/rag/chat/CitationDiagnostics.cpp
    ../app/rag/chat/ContextAssembler.cpp
    ../app/rag/chat/OllamaChatProvider.cpp
    ../app/rag/chat/PageImageRenderer.cpp
    ../app/rag/ui/AskPdfConversationView.cpp
    ../app/rag/ui/AskPdfProgress.cpp
    ../app/rag/ui/AskPdfState.cpp
    ../app/rag/ui/AskPdfTurnCard.cpp
    ../app/rag/ui/AskPdfWidget.cpp)
target_link_libraries(test_ask_pdf_workflow PRIVATE Qt6::Sql)

option(BUILD_RENDERING_BENCHMARKS "Build the optional rendering benchmark" OFF)
option(READIUM_BENCHMARK_OPTIMIZED "Measure the optimized rendering APIs" ON)
if(BUILD_RENDERING_BENCHMARKS)
    create_integration_test(rendering_benchmark
        benchmarks/rendering_benchmark.cpp NO_REGISTER)
    if(READIUM_BENCHMARK_OPTIMIZED)
        target_compile_definitions(rendering_benchmark PRIVATE READIUM_RENDER_OPTIMIZED)
    endif()
endif()

# ===== Smoke Test =====
add_executable(smoke_test smoke_test.cpp)
target_include_directories(smoke_test PRIVATE ${COMMON_INCLUDE_DIRS})
target_link_libraries(smoke_test PRIVATE
    Qt6::Core Qt6::Widgets Qt6::Test)
target_compile_definitions(smoke_test PRIVATE ${COMMON_DEFINITIONS})
set_target_properties(smoke_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
add_test(NAME smoke_test COMMAND smoke_test)
set_tests_properties(smoke_test PROPERTIES
    TIMEOUT 30
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# ===== Info =====
message(STATUS "Test Configuration:")
message(STATUS "  Qt6 version: ${Qt6_VERSION}")
message(STATUS "  Poppler-Qt6 found: ${POPPLER_QT6_FOUND}")

add_custom_target(run_all_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
    DEPENDS smoke_test
    COMMENT "Running all tests")
