#pragma once
#include <algorithm>
#include <vector>

namespace FlexProjection
{
struct FVert { float x, y, z, u, v; };

struct FaceMesh
{
	std::vector<unsigned short> rays, indices;
	std::vector<FVert> vertices;
	Vec3 forward{}, right{}, up{};
	bool valid = false;

	void Reset()
	{
		rays.clear();
		indices.clear();
		vertices.clear();
		valid = false;
	}

	void Add(int id, int grid, std::vector<int>& map)
	{
		int& index = map[id];
		if (index < 0)
		{
			index = static_cast<int>(rays.size());
			rays.push_back(static_cast<unsigned short>(id));
			vertices.push_back({ -1.f + 2.f * (id % (grid + 1)) / grid,
				-1.f + 2.f * (id / (grid + 1)) / grid, 0.5f, 0.f, 0.f });
		}
		indices.push_back(static_cast<unsigned short>(index));
	}

	bool Update(const std::vector<Vec3>& grid, const Vec3& f, const Vec3& r, const Vec3& u, bool& changed)
	{
		if (valid && (forward - f).Dot(forward - f) < 1e-14f
			&& (right - r).Dot(right - r) < 1e-14f && (up - u).Dot(up - u) < 1e-14f)
			return true;
		valid = false;
		changed = true;
		for (size_t i = 0; i < rays.size(); ++i)
		{
			const Vec3& ray = grid[rays[i]];
			const float depth = ray.Dot(f);
			if (!(depth > 0.001f)) return false;
			const float scale = 0.5f / depth;
			auto& v = vertices[i];
			v.u = 0.5f + ray.Dot(r) * scale;
			v.v = 0.5f - ray.Dot(u) * scale;
			if (!(v.u >= 0.f && v.u <= 1.f && v.v >= 0.f && v.v <= 1.f))
				return false;
		}
		forward = f;
		right = r;
		up = u;
		valid = true;
		return true;
	}
};

static void BuildMeshChunk(const std::vector<FVert>& vertices, const std::vector<unsigned short>& indices,
	size_t& base, int nMaxVerts, int nMaxIndices, std::vector<FVert>& chunkVertices,
	std::vector<unsigned short>& chunkIndices, std::vector<int>& remap)
{
	chunkVertices.clear(); chunkIndices.clear();
	remap.assign(vertices.size(), -1);
	while (base < indices.size() && chunkIndices.size() + 3 <= size_t(nMaxIndices))
	{
		int newVertices = 0;
		for (int t = 0; t < 3; ++t)
			newVertices += remap[indices[base + t]] < 0;
		if (chunkVertices.size() + newVertices > size_t(nMaxVerts)) break;
		for (int t = 0; t < 3; ++t)
		{
			const unsigned short original = indices[base++];
			int& index = remap[original];
			if (index < 0)
			{
				index = static_cast<int>(chunkVertices.size());
				chunkVertices.push_back(vertices[original]);
			}
			chunkIndices.push_back(static_cast<unsigned short>(index));
		}
	}
}

}
