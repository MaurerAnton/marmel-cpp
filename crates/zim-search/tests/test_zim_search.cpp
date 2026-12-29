// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive unit & integration tests for bundled crates/zim-search:
// ZIM v6 binary archive read/write (uncompressed, zlib, lzma2, zstd),
// HTML extraction, Okapi BM25 inverted index, disk vector store,
// multi-archive manager, MCP tool handlers, and HTTP web UI.

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <array>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "zim_search/zim_search.hpp"

using namespace marmel::test;
using namespace zim_search;

namespace {

std::vector<ZimWriteEntry> sample_entries() {
    return {
        ZimWriteEntry{
            'C',
            "A/Quantum_mechanics",
            "Quantum mechanics",
            "text/html",
            "<html><head><title>Quantum mechanics</title></head><body>"
            "<h1>Quantum mechanics</h1>"
            "<script>var ignored = 1;</script>"
            "<p>Quantum mechanics is a fundamental theory in physics describing nature at atomic scales &amp; subatomic particles.</p>"
            "<h2>Wave function</h2>"
            "<p>The Schrodinger equation governs wave function evolution in Hilbert space. See <a href=\"A/Relativity\">Relativity</a>.</p>"
            "</body></html>",
            std::nullopt,
        },
        ZimWriteEntry{
            'C',
            "A/Relativity",
            "General relativity",
            "text/html",
            "<html><head><title>General relativity</title></head><body>"
            "<h1>General relativity</h1>"
            "<p>Albert Einstein formulated general relativity in 1915 describing gravitation as spacetime curvature "
            "governed by the Einstein field equations relating energy momentum tensors to Riemannian geometry.</p>"
            "</body></html>",
            std::nullopt,
        },
        ZimWriteEntry{
            'C',
            "A/QM_Redirect",
            "QM Redirect",
            "text/html",
            "",
            std::string("A/Quantum_mechanics"),
        },
    };
}

} // namespace

MARMEL_TEST(zim_archive_all_four_compression_codecs) {
    TempDir tmp("zim_codecs");
    for (const std::string& codec : std::array<std::string, 4>{"none", "zlib", "lzma2", "zstd"}) {
        auto zim_path = tmp.path() / ("physics_" + codec + ".zim");
        ZimWriteOptions opts;
        opts.compression = codec;
        opts.main_page = "A/Quantum_mechanics";
        opts.metadata = {
            {"Title", "Physics Encyclopedia (" + codec + ")"},
            {"Creator", "marmel-cpp"},
            {"Language", "eng"},
            {"Date", "2026-12-29"},
        };
        ZimWriter::write(zim_path, sample_entries(), opts);

        auto arch = ZimArchive::open(zim_path);
        ASSERT_TRUE(arch != nullptr);
        auto meta = arch->metadata();
        ASSERT_EQ(meta.title, "Physics Encyclopedia (" + codec + ")");
        ASSERT_EQ(meta.language, "eng");

        auto qm = arch->read_by_url("A/Quantum_mechanics");
        ASSERT_TRUE(qm.has_value());
        ASSERT_EQ(qm->first, "text/html");
        ASSERT_CONTAINS(qm->second, "Schrodinger equation");

        // Redirect resolves to target article
        auto redir = arch->read_by_url("A/QM_Redirect");
        ASSERT_TRUE(redir.has_value());
        ASSERT_EQ(redir->first, "text/html");
        ASSERT_CONTAINS(redir->second, "Hilbert space");

        auto mp = arch->main_page();
        ASSERT_TRUE(mp.has_value());
        ASSERT_CONTAINS(mp->raw_content, "atomic scales");
    }
}

MARMEL_TEST(zim_html_extractor_and_chunking) {
    std::string html =
        "<html><head><title>Test &amp; Title</title><style>.x{color:red}</style></head>"
        "<body><h1>Intro</h1><p>First &lt;paragraph&gt; with &#65;.</p>"
        "<h2>Details</h2><p>Second paragraph linking <a href=\"A/Other\">Other</a>.</p></body></html>";

    ASSERT_EQ(extract_html_title(html), "Test & Title");
    auto headings = extract_headings(html);
    ASSERT_TRUE(headings.size() >= 2U);
    auto links = extract_internal_links(html);
    ASSERT_EQ(links.size(), 1U);
    ASSERT_EQ(links[0], "A/Other");

    std::string cleaned = clean_html(html);
    ASSERT_CONTAINS(cleaned, "First <paragraph> with A.");
    ASSERT_TRUE(cleaned.find("color:red") == std::string::npos);

    uint32_t next_id = 0;
    auto chunks = chunk_text(1, "A/Test", "Test", cleaned, 10, 2, std::nullopt, next_id);
    ASSERT_FALSE(chunks.empty());
    std::string snip = extract_snippet(cleaned, "paragraph", 80);
    ASSERT_CONTAINS(snip, "paragraph");
}

MARMEL_TEST(zim_bm25_semantic_hybrid_manager_and_mcp) {
    TempDir tmp("zim_manager");
    auto zim_dir = tmp.path() / "zims";
    auto idx_dir = tmp.path() / "indexes";
    std::filesystem::create_directories(zim_dir);
    std::filesystem::create_directories(idx_dir);

    ZimWriteOptions opts;
    opts.compression = "zstd";
    opts.metadata = {{"Title", "Science Mini"}, {"Language", "eng"}};
    ZimWriter::write(zim_dir / "science.zim", sample_entries(), opts);

    ArchiveManager mgr(zim_dir, idx_dir);
    mgr.set_embedder(std::make_shared<MockEmbedder>(64));

    auto listed = mgr.list_archives();
    ASSERT_EQ(listed.size(), 1U);
    ASSERT_EQ(listed[0].name, "science");

    // Build BM25 + semantic vector stages
    SemanticOptions sopts;
    size_t indexed = mgr.build_index("science", true, sopts);
    ASSERT_TRUE(indexed > 0U);

    // BM25 search
    auto bm25_res = mgr.search("science", "Schrodinger Hilbert", SearchMode::BM25, 0, 5, false);
    ASSERT_FALSE(bm25_res.results.empty());
    ASSERT_EQ(bm25_res.results[0].result.title, "Quantum mechanics");

    // Hybrid search (BM25 + MockEmbedder vector store)
    auto hyb_res = mgr.search("science", "Einstein spacetime curvature", SearchMode::Hybrid, 0, 5, false);
    ASSERT_FALSE(hyb_res.results.empty());
    ASSERT_EQ(hyb_res.results[0].result.title, "General relativity");

    // Paginated article read
    auto page = mgr.read_article_paginated("science", "A/Quantum_mechanics", false, 0, 500);
    ASSERT_CONTAINS(page.content, "Quantum mechanics");

    // MCP tool definitions & direct tool invocation
    ASSERT_TRUE(MCP_SERVER_INSTRUCTIONS != nullptr && std::string_view(MCP_SERVER_INSTRUCTIONS).size() > 20U);
    auto defs = build_mcp_tool_definitions();
    ASSERT_TRUE(defs.is_array() && !defs.empty());

    auto [list_out, list_err] = handle_mcp_tool_call(mgr, "list_archives", marmel::Json::object(), true);
    ASSERT_FALSE(list_err);
    ASSERT_CONTAINS(list_out, "science");

    auto [search_out, search_err] = handle_mcp_tool_call(
        mgr, "search", marmel::Json::object({{"query", "spacetime curvature"}}), true);
    ASSERT_FALSE(search_err);
    ASSERT_CONTAINS(search_out, "General relativity");

    // Web UI HTML builder
    std::string html = build_web_ui_html(library_supports_semantic(mgr));
    ASSERT_CONTAINS(html, "<html");
}

MARMEL_TEST(zim_multi_archive_semantic_scope_pagination_and_corrupt_rejection) {
    TempDir tmp("zim_multi_scope");
    auto zim_dir = tmp.path() / "zims";
    auto idx_dir = tmp.path() / "indexes";
    std::filesystem::create_directories(zim_dir);
    std::filesystem::create_directories(idx_dir);

    // Archive 1: 40 generated physics articles (exercises multi-cluster & pagination)
    std::vector<ZimWriteEntry> phys_entries;
    for (int i = 0; i < 40; ++i) {
        phys_entries.push_back(ZimWriteEntry{
            'C',
            "A/Particle_" + std::to_string(i),
            "Particle Physics Topic " + std::to_string(i),
            "text/html",
            "<html><body><h1>Particle " + std::to_string(i) + "</h1><p>Quantum chromodynamics boson lepton decay mode " +
                std::to_string(i) + " observed at collider detector with high energy precision tracking and calorimetry " +
                "measurements confirming standard model predictions across multiple scattering channels.</p></body></html>",
            std::nullopt,
        });
    }
    ZimWriteOptions phys_opts;
    phys_opts.compression = "zstd";
    phys_opts.metadata = {{"Title", "Particle Physics"}, {"Language", "eng"}};
    ZimWriter::write(zim_dir / "physics.zim", phys_entries, phys_opts);

    // Archive 2: math archive
    ZimWriteOptions math_opts;
    math_opts.compression = "zlib";
    math_opts.metadata = {{"Title", "Pure Mathematics"}, {"Language", "eng"}};
    ZimWriter::write(
        zim_dir / "math.zim",
        {
            ZimWriteEntry{
                'C',
                "A/Topology",
                "Algebraic Topology",
                "text/html",
                "<html><body><h1>Algebraic Topology</h1><p>Homology groups and fundamental group invariants "
                "classify topological spaces up to homotopy equivalence using exact sequences, CW complexes, "
                "covering spaces, and simplicial chain complexes in modern pure mathematics.</p></body></html>",
                std::nullopt,
            },
        },
        math_opts);

    ArchiveManager mgr(zim_dir, idx_dir);
    mgr.set_embedder(std::make_shared<MockEmbedder>(32));

    // SemanticScope::only("physics") builds vectors ONLY for physics, BM25-only for math!
    SemanticScope scope = SemanticScope::only({"physics"});
    ASSERT_TRUE(mgr.semantic_in_scope("physics", scope));
    ASSERT_FALSE(mgr.semantic_in_scope("math", scope));

    SemanticOptions sopts;
    sopts.lead_only = true;
    const size_t indexed_archives = mgr.ensure_all_indexed(scope, sopts);
    ASSERT_EQ(indexed_archives, 2U);

    // Physics has usable vectors (Hybrid default), Math is BM25-only!
    auto phys_eng = mgr.get_search_engine("physics", false);
    auto math_eng = mgr.get_search_engine("math", false);
    ASSERT_TRUE(phys_eng != nullptr && phys_eng->has_vectors());
    ASSERT_TRUE(math_eng != nullptr && !math_eng->has_vectors());
    ASSERT_EQ(math_eng->default_mode(), SearchMode::BM25);

    // Paginated search across physics (limit 5, offset 0 vs offset 5)
    auto page1 = mgr.search("physics", "Quantum chromodynamics", SearchMode::BM25, 0, 5, false);
    auto page2 = mgr.search("physics", "Quantum chromodynamics", SearchMode::BM25, 5, 5, false);
    ASSERT_EQ(page1.results.size(), 5U);
    ASSERT_TRUE(page1.has_more);
    ASSERT_EQ(page2.results.size(), 5U);
    ASSERT_NE(page1.results[0].result.article_url, page2.results[0].result.article_url);

    // Cross-archive search (archive == nullopt) finds math article cleanly
    auto cross = mgr.search(std::nullopt, "Homology groups", SearchMode::BM25, 0, 5, false);
    ASSERT_FALSE(cross.results.empty());
    ASSERT_EQ(cross.results[0].archive, "math.zim");
    ASSERT_EQ(cross.results[0].result.title, "Algebraic Topology");

    // Paginated article listing with filter
    auto list_pg = mgr.list_articles_paginated("physics", std::string_view("Particle_1"), 0, 10);
    ASSERT_FALSE(list_pg.entries.empty());

    // Corrupt ZIM magic must throw cleanly rather than segfaulting
    const auto bad_zim = tmp.path() / "corrupt.zim";
    {
        std::ofstream ofs(bad_zim, std::ios::binary);
        ofs << "NOT_A_VALID_ZIM_HEADER_BYTES_00000000000000000000000000000000000000000000000000000000";
    }
    ASSERT_THROWS(ZimArchive::open(bad_zim), std::exception);
}

MARMEL_TEST(zim_default_embedder_honest_error_mcp_refusal_and_live_http_embedder) {
    struct EnvGuard {
        std::string key;
        std::optional<std::string> prev;
        explicit EnvGuard(std::string k) : key(std::move(k)) {
            if (const char* v = std::getenv(key.c_str())) prev = std::string(v);
        }
        ~EnvGuard() {
            if (prev.has_value()) {
                ::setenv(key.c_str(), prev->c_str(), 1);
            } else {
                ::unsetenv(key.c_str());
            }
        }
    };

    EnvGuard g_ep("ZIM_EMBED_ENDPOINT");
    EnvGuard g_model("ZIM_EMBED_MODEL");
    EnvGuard g_dim("ZIM_EMBED_DIM");
    ::unsetenv("ZIM_EMBED_ENDPOINT");
    ::unsetenv("ZIM_EMBED_MODEL");
    ::unsetenv("ZIM_EMBED_DIM");

    // 1. default_embedder() MUST throw ErrorKind::Embedding when ZIM_EMBED_ENDPOINT is unset
    bool threw_embedding_err = false;
    try {
        (void)default_embedder();
    } catch (const ZimSearchError& ex) {
        threw_embedding_err = (ex.kind() == ErrorKind::Embedding) &&
                              (ex.detail().find("ZIM_EMBED_ENDPOINT") != std::string::npos);
    }
    ASSERT_TRUE(threw_embedding_err);

    // 2. MCP index_archive(semantic=true) without configured embedder returns is_error=true
    //    while still leaving the BM25 lexical index built and searchable!
    TempDir tmp("zim_http_emb");
    auto zim_dir = tmp.path() / "zims";
    auto idx_dir = tmp.path() / "indexes";
    std::filesystem::create_directories(zim_dir);
    std::filesystem::create_directories(idx_dir);

    ZimWriteOptions opts;
    opts.compression = "zstd";
    opts.metadata = {{"Title", "Science Embed"}, {"Language", "eng"}};
    ZimWriter::write(zim_dir / "science.zim", sample_entries(), opts);

    ArchiveManager mgr_unconfigured(zim_dir, idx_dir);
    auto [idx_msg, idx_err] = handle_mcp_tool_call(
        mgr_unconfigured,
        "index_archive",
        marmel::Json::object({{"archive", "science"}, {"semantic", true}}),
        false);
    ASSERT_TRUE(idx_err);
    ASSERT_CONTAINS(idx_msg, "ZIM_EMBED_ENDPOINT");
    ASSERT_CONTAINS(idx_msg, "BM25");

    // BM25 search works immediately despite semantic refusal
    auto bm25_only = mgr_unconfigured.search("science", "Hilbert space", SearchMode::BM25, 0, 5, false);
    ASSERT_FALSE(bm25_only.results.empty());
    ASSERT_EQ(bm25_only.results[0].result.title, "Quantum mechanics");

    // 3. Real HttpEmbedder wired via ZIM_EMBED_ENDPOINT over loopback MockHttpServer!
    std::atomic<int> embed_calls{0};
    MockHttpServer emb_srv([&](const HttpRequest& req) -> HttpResponse {
        ++embed_calls;
        marmel::Json body = marmel::Json::parse(req.body);
        std::vector<std::string> inputs;
        if (const auto* inp = body.get("input")) {
            if (inp->is_array()) {
                for (const auto& item : inp->as_array()) inputs.push_back(item.as_string());
            } else if (inp->is_string()) {
                inputs.push_back(inp->as_string());
            }
        }
        marmel::Json::Array data;
        for (size_t i = 0; i < inputs.size(); ++i) {
            const bool is_rel = (inputs[i].find("Einstein") != std::string::npos ||
                                 inputs[i].find("relativity") != std::string::npos ||
                                 inputs[i].find("spacetime") != std::string::npos);
            marmel::Json::Array vec = is_rel
                ? marmel::Json::Array{marmel::Json(0.1), marmel::Json(0.95), marmel::Json(0.2), marmel::Json(0.0)}
                : marmel::Json::Array{marmel::Json(0.95), marmel::Json(0.1), marmel::Json(0.0), marmel::Json(0.2)};
            data.push_back(marmel::Json::object({
                {"index", static_cast<unsigned long long>(i)},
                {"embedding", marmel::Json(std::move(vec))},
            }));
        }
        HttpResponse resp;
        resp.status = 200;
        resp.content_type = "application/json";
        resp.body = marmel::Json::object({{"data", marmel::Json(std::move(data))}}).dump();
        return resp;
    });

    const std::string ep_url = emb_srv.base_url() + "/v1/embeddings";
    ::setenv("ZIM_EMBED_ENDPOINT", ep_url.c_str(), 1);
    ::setenv("ZIM_EMBED_MODEL", "test-embed-v1", 1);
    ::setenv("ZIM_EMBED_DIM", "4", 1);

    auto http_emb = default_embedder();
    ASSERT_TRUE(http_emb != nullptr);
    ASSERT_EQ(http_emb->model_name(), "test-embed-v1");
    ASSERT_EQ(http_emb->dimension(), 4U);

    ArchiveManager mgr_live(zim_dir, tmp.path() / "idx_live");
    SemanticOptions sopts;
    sopts.lead_only = true;
    const size_t n = mgr_live.build_index("science", true, sopts);
    ASSERT_TRUE(n > 0U);
    ASSERT_TRUE(embed_calls.load() >= 1);

    auto sem_res = mgr_live.search("science", "Einstein spacetime", SearchMode::Semantic, 0, 5, false);
    ASSERT_FALSE(sem_res.results.empty());
    ASSERT_EQ(sem_res.results[0].result.title, "General relativity");
}

MARMEL_TEST_MAIN()
