#include "AppBootstrap.h"
#include "controller/DocumentOrchestrator.h"
#include "managers/RecentFilesManager.h"
#include "managers/ThemeManager.h"
#include "model/DocumentModel.h"
#include "model/PageModel.h"
#include "model/RenderModel.h"
#include "rag/config/RagSettings.h"
#include "rag/controller/RagDocumentCoordinator.h"
#include "rag/conversation/RagConversationStore.h"

AppComponents AppBootstrap::assemble(double dpiX, double dpiY) {
    AppComponents deps;

    // ── Layer 1: Model ──
    deps.renderModel = new RenderModel(dpiX, dpiY);
    deps.documentModel = new DocumentModel(deps.renderModel);
    deps.pageModel = new PageModel(deps.renderModel);
    deps.recentFilesManager = new RecentFilesManager();

    // ── Layer 3: Application (Controllers + Orchestrators) ──
    deps.themeManager = new ThemeManager();
    deps.documentOrchestrator =
        new DocumentOrchestrator(deps.documentModel, deps.pageModel,
                                 deps.renderModel, deps.recentFilesManager);
    deps.ragDocumentCoordinator = new Rag::RagDocumentCoordinator(
        deps.documentModel, {}, deps.documentModel, {}, {},
        Rag::RagSettings::load(),
        std::make_shared<Rag::JsonConversationStore>(
            Rag::JsonConversationStore::defaultPath()));
    deps.ragDocumentCoordinator->cleanupVectorStorage();

    return deps;
}
