#pragma once

namespace Opcode
{
// CObjectSpace always uses an unquantized, complete no-leaf OPCODE tree.
// Emit that layout directly. Keep the engine's triangle IDs, split rules
// and child order. All queries still use OPCODE's own traversal functions.
struct LevelTreeBuilder
{
	using Node = AABBNoLeafNode;
	const CDB::TRI* faces;
	const Fvector* vertices;

	Point vertex(u32 index) const
	{
		const auto& p = vertices[index];
		return Point(p.x, p.y, p.z);
	}

	uintptr_t emit(Node* out, Node* input, u32 count, u32 depth) const
	{
		if (count == 1) return (input->mData << 1) | 1;
		if (depth > 128) return 0;

		Point low(flt_max, flt_max, flt_max), high(flt_min, flt_min, flt_min);
		Point mean(0, 0, 0);
		for (u32 i = 0; i < count; ++i)
		{
			const auto& tri = faces[input[i].mData];
			const Point a = vertex(tri.verts[0]), b = vertex(tri.verts[1]), c = vertex(tri.verts[2]);
			low.Min(a).Min(b).Min(c);
			high.Max(a).Max(b).Max(c);
			const auto& center = input[i].mAABB.mCenter;
			mean.x += center.x;
			mean.y += center.y;
			mean.z += center.z;
		}
		mean /= float(count);

		// OPC_AABBTree.cpp chooses the axis by sample variance. The split
		// calls GetSplittingValueEx (box midpoint), not the separate triangle
		// builder overload named GetSplittingValue. Ties go to the negative side.
		Point variance(0, 0, 0);
		for (u32 i = 0; i < count; ++i)
		{
			const auto& center = input[i].mAABB.mCenter;
			const float dx = center.x - mean.x, dy = center.y - mean.y, dz = center.z - mean.z;
			variance.x += dx * dx;
			variance.y += dy * dy;
			variance.z += dz * dz;
		}
		variance /= float(count - 1);
		const auto axis = variance.LargestAxis();
		AABB box;
		box.SetMinMax(low, high);
		const float split = box.GetCenter(axis);
		u32 positive = 0;
		for (u32 i = 0; i < count; ++i)
		{
			if (input[i].mAABB.mCenter[axis] > split)
			{
				if (positive != i)
				{
					std::swap(input[positive].mAABB.mCenter, input[i].mAABB.mCenter);
					std::swap(input[positive].mData, input[i].mData);
				}
				++positive;
			}
		}
		if (!positive || positive == count) positive = count / 2;

		// A subtree over k faces always uses k-1 nodes. Its two output
		// ranges are [1, positive) and [positive, count-1). Output starts
		// at or after input. Finish the right range before the left can
		// overwrite its scratch space. Publish the parent last.
		const auto right = emit(out + positive, input + positive, count - positive, depth + 1);
		if (!right) return 0;
		const auto left = emit(out + 1, input, positive, depth + 1);
		if (!left) return 0;
		box.GetCenter(out->mAABB.mCenter);
		box.GetExtents(out->mAABB.mExtents);
		out->mData = left;
		out->mData2 = right;
		return reinterpret_cast<uintptr_t>(out);
	}

	OPCODE_Model* create(u32 count, u32 vertex_count) const
	{
		auto* output = CNEW(AABBNoLeafTree)();
		output->mNbNodes = count - 1;
		// The extra slot lets the output array double as the scratch array.
		// Before splitting, each entry stores one triangle ID and centroid.
		Node* nodes = output->mNodes = CALLOC(Node, count);
		R_ASSERT(nodes);
		u32 degenerate = 0;
		for (u32 i = 0; i < count; ++i)
		{
			const auto* ids = faces[i].verts;
			R_ASSERT2(ids[0] < vertex_count && ids[1] < vertex_count && ids[2] < vertex_count,
				"Invalid triangle in level collision model");
			degenerate += ids[0] == ids[1] || ids[0] == ids[2] || ids[1] == ids[2];
			const Point a = vertex(ids[0]), b = vertex(ids[1]), c = vertex(ids[2]);
			new (nodes + i) Node();
			nodes[i].mAABB.mCenter = (a + b + c) * INV3;
			nodes[i].mData = i;
		}
		if (degenerate)
			Msg("OPCODE WARNING: found %u degenerate faces in model! Collision might report wrong results!", degenerate);
		if (!emit(nodes, nodes, count, 0))
		{
			CDELETE(output);
			return nullptr;
		}
		auto* model = CNEW(OPCODE_Model)();
		model->mNoLeaf = true;
		model->mQuantized = false;
		model->mTree = output;
		return model;
	}

	static void build(CDB::MODEL& level)
	{
		const LevelTreeBuilder builder{level.tris, level.verts};
		const auto count = level.tris_count;
		auto* tree = count >= 2 ? builder.create(count, level.verts_count) : nullptr;
		if (!tree)
		{
			level.build_tree();
			return;
		}

		level.tree = tree;
		level.status = CDB::MODEL::S_READY;
	}
};
}
