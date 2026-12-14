// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  cli_conv_models_recommend.h: which locally built model `conv models
 *         list` marks for this PC (the Dashboard's "Recommended for this PC").
 */

#include "catch_amalgamated.hpp"

#include "cli_conv_models_recommend.h"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

std::string
model_json(const char *name, const char *eps, bool buildable)
{
	const std::string sha(64, name[0] == 'm' ? 'a' : 'b');
	std::string j = std::string("{ \"name\": \"") + name +
	                "\", \"version\": \"1.0.0\", \"task\": \"splats-mono\", \"license\": { \"spdx\": \"x\", "
	                "\"commercial\": false }, ";
	if (buildable) {
		j += "\"local_build\": { \"script\": \"s.py\", \"deterministic\": true, \"recipe\": \"r\", "
		     "\"variant\": \"v\", "
		     "\"tool\": { \"id\": \"t\", \"catalog_id\": \"c\", \"min_version\": \"1.0.0\", \"signer\": "
		     "\"first-party\" }, \"sources\": [{ \"role\": \"checkpoint\", \"url\": "
		     "\"https://example.invalid/c\", "
		     "\"revision\": \"1\", \"sha256\": \"" +
		     sha +
		     "\", \"size\": 10, \"license\": { \"id\": \"l\", \"name\": \"L\", \"link\": "
		     "\"https://example.invalid/l\", \"text\": \"l.txt\", \"text_sha256\": \"" +
		     sha +
		     "\" } }], \"needs\": { \"ram_mb\": 64, \"disk_mb\": 1, \"os\": [\"windows>=10.0.19041\"] } }, ";
	}
	return j + "\"variants\": [{ \"id\": \"v\", \"ep\": " + eps +
	       ", \"files\": [{ \"role\": \"model\", \"format\": \"onnx\", " + "\"sha256\": \"" + sha +
	       "\", \"size\": 10 }] }] }";
}

//! The shape of the open provider's buildable pack; the names are the test's own.
std::unique_ptr<conv_pack>
sharp_like(bool buildable = true)
{
	const std::string j =
	    "{ \"schema\": 2, \"pack\": \"p\", \"provider\": \"open\", \"defaults\": { \"splats-mono\": { \"low\": "
	    "\"m-int4\", \"medium\": \"m-fp16\", \"high\": \"m-full\" } }, \"models\": [" +
	    model_json("m-int4", "[\"openvino\", \"cpu\"]", buildable) + "," +
	    model_json("m-full", "[\"dml\", \"openvino\", \"cpu\"]", buildable) + "," +
	    model_json("m-fp16", "[\"dml\"]", buildable) + "] }";
	std::unique_ptr<conv_pack> p(new conv_pack());
	char err[256] = {0};
	const bool ok = conv_pack_parse(j.c_str(), ".", p.get(), err, sizeof(err));
	INFO(err);
	REQUIRE(ok);
	return p;
}

const cli_conv_gpu UHD{"Intel(R) UHD Graphics", 0x8086, 128, false};
const cli_conv_gpu ARC{"Intel(R) Arc(TM) 140V GPU (16GB)", 0x8086, 128, false};
const cli_conv_gpu UNSURE{"Intel(R) Graphics", 0x8086, 128, false};
const cli_conv_gpu WARP{"Microsoft Basic Render Driver", 0x1414, 0, true};

cli_conv_gpu
nvidia(uint64_t mb)
{
	return {"NVIDIA GeForce RTX Laptop GPU", 0x10de, mb, false};
}

cli_conv_machine
pc(std::vector<cli_conv_gpu> gpus, uint64_t ram_mb = 32500)
{
	return {true, true, ram_mb, true, std::move(gpus)};
}

struct answer
{
	std::string model;
	std::string why, int4, full, fp16;
};

answer
ask(const cli_conv_machine &mc)
{
	const auto p = sharp_like();
	const auto recs = cli_conv_models_recommend(p.get(), mc);
	answer a;
	if (recs.empty()) {
		return a;
	}
	REQUIRE(recs.size() == 1);
	CHECK(recs[0].task == "splats-mono");
	a.model = recs[0].model;
	int picks = 0;
	for (uint32_t i = 0; i < p->model_count; i++) {
		const char *name = p->models[i].name;
		bool rec = false;
		const char *note = cli_conv_recommend_note(recs, name, &rec);
		REQUIRE(note != nullptr); // every model says something
		picks += rec ? 1 : 0;
		(rec                             ? a.why
		 : std::string(name) == "m-int4" ? a.int4
		 : std::string(name) == "m-full" ? a.full
		                                 : a.fp16) = note;
	}
	CHECK(picks == 1); // exactly one
	return a;
}

} // namespace

TEST_CASE("cli_conv_recommend: the pack's ep lists are parsed")
{
	const auto p = sharp_like();
	CHECK(std::string(p->models[1].variants[0].ep) == "dml,openvino,cpu");
	CHECK(cli_conv_model_has_ep(&p->models[1], "dml"));
	CHECK(cli_conv_model_has_ep(&p->models[1], "cpu"));
	CHECK_FALSE(cli_conv_model_has_ep(&p->models[0], "dml"));
	CHECK_FALSE(cli_conv_model_has_ep(&p->models[2], "openvino"));
	CHECK_FALSE(cli_conv_model_has_ep(&p->models[1], "open")); // whole names only
}

TEST_CASE("cli_conv_recommend: an 8 GB NVIDIA laptop with Intel UHD graphics gets the graphics-card model")
{
	const answer a = ask(pc({UHD, nvidia(7948), WARP}));
	CHECK(a.model == "m-fp16");
	CHECK(a.why == "Runs on your NVIDIA graphics card");
	CHECK(a.int4 == "Slower: runs on the processor");
	CHECK(a.full == "Slower: runs on the processor");
}

TEST_CASE("cli_conv_recommend: 10 GB, 6 GB and AMD cards")
{
	const answer ten = ask(pc({nvidia(10053)}));
	CHECK(ten.model == "m-fp16");
	CHECK(ten.full == "Uses more graphics memory");
	CHECK(ten.int4 == "Slower: runs on the processor");
	CHECK(ask(pc({nvidia(6144)})).model == "m-fp16");
	CHECK(ask(pc({nvidia(6143)})).model == "m-int4");
	const answer amd = ask(pc({{"AMD Radeon RX 7800 XT", 0x1002, 16368, false}}));
	CHECK(amd.model == "m-fp16");
	CHECK(amd.why == "Runs on your AMD graphics card");
	// The largest card counts, whatever the order.
	CHECK(ask(pc({nvidia(4000), nvidia(8000)})).model == "m-fp16");
}

TEST_CASE("cli_conv_recommend: a 4 GB card gets the small model")
{
	const answer a = ask(pc({UHD, nvidia(3965)}));
	CHECK(a.model == "m-int4");
	CHECK(a.why == "Runs on the processor: the larger models need a graphics card with more memory");
	CHECK(a.full == "Slower: runs on the processor");
	CHECK(a.fp16 == "Not used on this PC: needs a graphics card with more memory");
}

TEST_CASE("cli_conv_recommend: Intel Arc and Iris Xe get the full model")
{
	const answer a = ask(pc({ARC, WARP}));
	CHECK(a.model == "m-full");
	CHECK(a.why == "Runs on your Intel graphics");
	CHECK(a.int4 == "Smaller and less precise");
	CHECK(a.fp16 == "Not used on this PC: needs an NVIDIA or AMD graphics card");
	CHECK(ask(pc({{"Intel(R) Iris(R) Xe Graphics", 0x8086, 128, false}})).model == "m-full");
	CHECK(ask(pc({ARC, nvidia(3965)})).model == "m-full"); // the small card does not take it away
	// With a large enough card too, the card wins; nothing else is said to be on the processor.
	const answer both = ask(pc({ARC, nvidia(7948)}));
	CHECK(both.model == "m-fp16");
	CHECK(both.full == "Slower on this PC");
}

TEST_CASE("cli_conv_recommend: no usable graphics gets the small model")
{
	for (const auto &gpus : std::vector<std::vector<cli_conv_gpu>>{{}, {WARP}, {UHD, WARP}}) {
		const answer a = ask(pc(gpus));
		CHECK(a.model == "m-int4");
		CHECK(a.why == "Runs on the processor: this PC has no graphics card the larger models can use");
		CHECK(a.full == "Slower: runs on the processor");
	}
	// An integrated non-Intel GPU is not a graphics card.
	CHECK(ask(pc({{"AMD Radeon(TM) Graphics", 0x1002, 512, false}})).model == "m-int4");
}

TEST_CASE("cli_conv_recommend: little system memory gets the small model whatever the card")
{
	const answer a = ask(pc({nvidia(7948)}, 8100));
	CHECK(a.model == "m-int4");
	CHECK(a.why == "Runs on the processor: the larger models need 16 GB of memory");
	CHECK(a.fp16 == "Needs 16 GB of memory");
	CHECK(a.full == "Needs 16 GB of memory");
	CHECK(ask(pc({nvidia(7948)}, 15 * 1024)).model == "m-fp16"); // a 16 GB PC reads a little less than 16384
}

TEST_CASE("cli_conv_recommend: a PC that cannot be classified gets nothing")
{
	CHECK(ask(pc({UNSURE})).model.empty());
	CHECK(ask(pc({UNSURE, nvidia(7948)})).model == "m-fp16"); // the card decides
	cli_conv_machine mc = pc({nvidia(7948)});
	mc.gpus_known = false;
	CHECK(ask(mc).model.empty());
	mc = pc({nvidia(7948)});
	mc.ram_known = false;
	CHECK(ask(mc).model.empty());
	mc = pc({nvidia(7948)});
	mc.windows = false;
	CHECK(ask(mc).model.empty());
}

TEST_CASE("cli_conv_recommend: only names the pack offers, and only where there is a choice")
{
	const cli_conv_machine mc = pc({nvidia(7948)});
	CHECK(cli_conv_models_recommend(sharp_like(false).get(), mc).empty()); // downloaded models: not built here
	auto p = sharp_like();
	p->default_count = 0;
	CHECK(cli_conv_models_recommend(p.get(), mc).empty());
	// No medium default: the card model is never named; 8 GB is not enough for the full one.
	p = sharp_like();
	p->defaults[0].medium[0] = '\0';
	const auto recs = cli_conv_models_recommend(p.get(), mc);
	REQUIRE(recs.size() == 1);
	CHECK(recs[0].model == "m-int4");
	bool rec = true;
	CHECK(cli_conv_recommend_note(recs, "m-fp16", &rec) == nullptr);
	CHECK_FALSE(rec);
	CHECK(cli_conv_models_recommend(p.get(), pc({nvidia(12000)}))[0].model == "m-full");
}
