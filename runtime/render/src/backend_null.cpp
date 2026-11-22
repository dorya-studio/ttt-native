// SPDX-License-Identifier: GPL-3.0-or-later
//
// The null backend (backend.h): no GPU. Textures keep their size and format only; draws are
// counted; readback gives zeros. It lets the CPU half of rt_render (the front end, the shadow
// memory, the targets and the texture cache, refusals) build and run its tests on any host.
#include <map>

#include "backend.h"

namespace rt::render {

namespace {

class NullBackend final : public Backend {
public:
	bool open(void*, bool, bool, std::string*) override { return true; }
	const char* name() const override { return "null"; }
	int create_texture(uint32_t w, uint32_t h, TexFmt f, bool, const void*, size_t) override {
		tex_[++next_] = Tex{w, h, f};
		return next_;
	}
	void release_texture(int id) override { tex_.erase(id); }
	std::shared_ptr<void> make_image(uint32_t w, uint32_t h, const void*) override {
		return std::make_shared<Tex>(Tex{w, h, TexFmt::RGBA8});
	}
	int adopt_image(const std::shared_ptr<void>& img) override {
		tex_[++next_] = *static_cast<const Tex*>(img.get());
		return next_;
	}
	void update_texture(int, Rect, const void*, size_t) override {}
	void copy_texture(int, int, Rect, int, int) override {}
	void stretch_texture(int, int) override {}
	void draw(const DrawCall&) override {}
	void present(const PresentDesc&) override {}
	void set_drawable_size(uint32_t, uint32_t) override {}
	bool read_texture(int id, Rect r, std::vector<uint8_t>* out) override {
		const auto it = tex_.find(id);
		if (it == tex_.end()) return false;
		const size_t bpt = it->second.f == TexFmt::R8U ? 1 : 4;
		out->assign(size_t(r.w) * size_t(r.h) * bpt, 0);
		return true;
	}

private:
	struct Tex {
		uint32_t w, h;
		TexFmt f;
	};
	std::map<int, Tex> tex_;
	int next_ = 0;
};

}  // namespace

std::unique_ptr<Backend> make_null_backend() { return std::make_unique<NullBackend>(); }

#if !RT_RENDER_METAL
std::unique_ptr<Backend> make_metal_backend() { return nullptr; }
#endif
#if !RT_RENDER_D3D11
std::unique_ptr<Backend> make_d3d11_backend() { return nullptr; }
#endif

}  // namespace rt::render
