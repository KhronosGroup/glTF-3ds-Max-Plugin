/*
 * Copyright (c) 2024-2026 The Khronos Group Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
 //**************************************************************************/
 // AUTHOR: Satoshi Hayashi 
 //***************************************************************************/

#include "KHRglTFExporter.h"
#include <wM3.h>

#include <algorithm>
#include <list>
#include <map>
#include <vector>

namespace {

//----------------------------------------------------------------------
// Frame list helpers
//----------------------------------------------------------------------

// Appends the frame t. If the previous sample (preT) is not already the last entry, it is added first so that
// the flat segment before the change is preserved.
void AppendChangedFrame(Tab<TimeValue>& list, TimeValue preT, TimeValue t)
{
	if (list.Count() > 0 && list[list.Count() - 1] != preT)
		list.Append(1, &preT);
	list.Append(1, &t);
}

void AppendChangedFrame(std::list<TimeValue>& list, TimeValue preT, TimeValue t)
{
	if (!list.empty() && list.back() != preT)
		list.push_back(preT);
	list.push_back(t);
}

// Samples a controller once per frame over the animation range and records every frame where the value changes.
// preValue must be a value that can never occur, so the first frame is always recorded.
template <typename T>
void GetFullFrameAnimationValue(Control* pC, std::list<TimeValue>& FrameList, T preValue)
{
	const Interval range = GetCOREInterface()->GetAnimRange();
	const TimeValue step = std::max<TimeValue>(GetTicksPerFrame(), 1);	// a zero step would loop forever

	FrameList.clear();

	TimeValue preT = 0;
	for (TimeValue t = range.Start(); t <= range.End(); t += step) {
		T value;
		pC->GetValue(t, &value, FOREVER);

		if (preValue != value)
			AppendChangedFrame(FrameList, preT, t);

		preValue = value;
		preT = t;
	}
}

//----------------------------------------------------------------------
// Bezier key reading (position controllers)
//----------------------------------------------------------------------

const Class_ID kBezFloatClassID(HYBRIDINTERP_FLOAT_CLASS_ID, 0);
const Class_ID kBezPositionClassID(HYBRIDINTERP_POSITION_CLASS_ID, 0);

// Raw bezier data of one key, independent of whether it came from one Point3 controller or three float controllers
struct RawBezKey {
	Point3 val    {0.0f, 0.0f, 0.0f};
	Point3 intan  {0.0f, 0.0f, 0.0f};
	Point3 outtan {0.0f, 0.0f, 0.0f};
};

// A single Bezier Position controller holding Point3 keys
bool ReadPoint3Keys(Control* pCtrl, int num, std::vector<RawBezKey>& out)
{
	IKeyControl* pKeys = GetKeyControlInterface(pCtrl);
	if (!pKeys || pKeys->GetNumKeys() != num) return false;

	out.resize(num);
	for (int i = 0; i < num; ++i) {
		IBezPoint3Key key;
		pKeys->GetKey(i, &key);
		out[i].val    = key.val;
		out[i].intan  = key.intan;
		out[i].outtan = key.outtan;
	}
	return true;
}

// Independent Bezier Float controllers on X, Y and Z (Position XYZ style)
bool ReadXYZFloatKeys(Control* pCtrl, int num, std::vector<RawBezKey>& out)
{
	Control*     pCtrls[3] = { pCtrl->GetXController(), pCtrl->GetYController(), pCtrl->GetZController() };
	IKeyControl* pKeys[3]  = {};

	for (int a = 0; a < 3; ++a) {
		if (!pCtrls[a] || pCtrls[a]->ClassID() != kBezFloatClassID) return false;
		pKeys[a] = GetKeyControlInterface(pCtrls[a]);
		if (!pKeys[a] || pKeys[a]->GetNumKeys() != num) return false;
	}

	out.resize(num);
	for (int i = 0; i < num; ++i) {
		IBezFloatKey k[3];
		for (int a = 0; a < 3; ++a)
			pKeys[a]->GetKey(i, &k[a]);

		out[i].val    = Point3(k[0].val,    k[1].val,    k[2].val);
		out[i].intan  = Point3(k[0].intan,  k[1].intan,  k[2].intan);
		out[i].outtan = Point3(k[0].outtan, k[1].outtan, k[2].outtan);
	}
	return true;
}

// prevT / nextT are null for the first / last key, which then get a zero tangent
AnimKeyInfo BuildKeyInfo(const RawBezKey& raw, TimeValue t, const TimeValue* prevT, const TimeValue* nextT)
{
	AnimKeyInfo info;
	info.val    = raw.val;
	info.inTan  = Point3(0.0f, 0.0f, 0.0f);
	info.outTan = Point3(0.0f, 0.0f, 0.0f);

	if (prevT) info.inTan  = -raw.intan  * static_cast<float>(t - *prevT) / 3.0f;
	if (nextT) info.outTan =  raw.outtan * static_cast<float>(*nextT - t) / 3.0f;
	return info;
}

} // namespace

//======================================================================
//======================================================================
void glTFExporter_Core::CreateAnimation(void)
{
	INode* pRoot = GetCOREInterface()->GetRootNode();
	for (int i = 0; i < pRoot->NumChildren(); i++)
		CreateAnimationRec(pRoot->GetChildNode(i));
}

//======================================================================
//======================================================================
void glTFExporter_Core::GetFulFrameAnimation(INode* pNode, Tab<TimeValue>& PosFrameList, Tab<TimeValue>& RotFrameList, Tab<TimeValue>& SclFrameList)
{
	const Interval range = GetCOREInterface()->GetAnimRange();
	const TimeValue step = std::max<TimeValue>(GetTicksPerFrame(), 1);	// a zero step would loop forever
	const bool parentIsRoot = pNode->GetParentNode()->IsRootNode();

	TimeValue preT = 0;
	Point3 prePos(-1000, -1000, -99);
	Point3 preScl(-1000, -1000, -99);
	Quat preRot(-1000.0f, -1000.0f, -99.0f, 0.0f);

	for (TimeValue t = range.Start(); t <= range.End(); t += step) {
		Matrix3 tm = pNode->GetNodeTM(t);
		if (parentIsRoot) tm = tm * YupTM;
		else tm = tm * Inverse(pNode->GetParentTM(t));

		AffineParts parts;
		decomp_affine(tm, &parts);

		if (prePos != parts.t)                       AppendChangedFrame(PosFrameList, preT, t);
		if (preRot != parts.q)                       AppendChangedFrame(RotFrameList, preT, t);
		if (FLength(preScl - parts.k) > 0.0001f)     AppendChangedFrame(SclFrameList, preT, t);

		prePos = parts.t;
		preRot = parts.q;
		preScl = parts.k;
		preT = t;
	}
}

//======================================================================
//======================================================================
void glTFExporter_Core::GetFullFrameAnimationColor(Control* pC, std::list<TimeValue>& FrameList)
{
	GetFullFrameAnimationValue<AColor>(pC, FrameList, AColor(-1.0f, -1.0f, -1.0f, -1.0f));
}

//======================================================================
//======================================================================
void glTFExporter_Core::GetFullFrameAnimationInt(Control* pC, std::list<TimeValue>& FrameList)
{
	GetFullFrameAnimationValue<int>(pC, FrameList, -100000);
}

//======================================================================
//======================================================================
void glTFExporter_Core::GetFullFrameAnimationFloat(Control* pC, std::list<TimeValue>& FrameList)
{
	GetFullFrameAnimationValue<float>(pC, FrameList, -100000.0f);
}

//======================================================================
// Reads the bezier keys of a position controller and converts them to in/out tangents per key time.
//======================================================================
void GetXYZKeyInTanOutTanList(Control* pCtrl, std::map<TimeValue, AnimKeyInfo>& keyInfo)
{
	keyInfo.clear();
	if (!pCtrl) return;

	const int num = pCtrl->NumKeys();
	if (num <= 0) return;

	std::vector<RawBezKey> raw;
	const bool ok = (pCtrl->ClassID() == kBezPositionClassID)
		? ReadPoint3Keys(pCtrl, num, raw)
		: ReadXYZFloatKeys(pCtrl, num, raw);
	if (!ok) return;

	std::vector<TimeValue> times(num);
	for (int i = 0; i < num; ++i)
		times[i] = pCtrl->GetKeyTime(i);

	for (int i = 0; i < num; ++i) {
		const TimeValue* prevT = (i > 0)       ? &times[i - 1] : nullptr;
		const TimeValue* nextT = (i < num - 1) ? &times[i + 1] : nullptr;
		keyInfo[times[i]] = BuildKeyInfo(raw[i], times[i], prevT, nextT);
	}
}

//======================================================================
//======================================================================
void glTFExporter_Core::CreateKeyFrameList(Control* pCtrl, Tab<TimeValue>& KeyFrameList, BOOL Clear)
{
	if (Clear)
		KeyFrameList.ZeroCount();

	if (!pCtrl) return;

	const int num = pCtrl->NumKeys();
	for (int i = 0; i < num; i++) {
		TimeValue t = pCtrl->GetKeyTime(i);
		KeyFrameList.Append(1, &t);
	}
}

//======================================================================
//======================================================================
void glTFExporter_Core::CreateKeyFrameList(Control* pCtrl, std::list<TimeValue>& KeyFrameList, BOOL Clear)
{
	if (Clear)
		KeyFrameList.clear();

	if (!pCtrl) return;

	const int num = pCtrl->NumKeys();
	for (int i = 0; i < num; i++) {
		const TimeValue t = pCtrl->GetKeyTime(i);
		if (std::find(KeyFrameList.begin(), KeyFrameList.end(), t) == KeyFrameList.end())
			KeyFrameList.push_back(t);
	}
}

//======================================================================
// Writes the translation / rotation / scale / morph weight animation of pNode (and its children).
//
// The three accessor/bufferView/sampler/channel blocks of the original were identical except for the
// output data, so they now share the lambdas below.
//======================================================================
void glTFExporter_Core::CreateAnimationRec(INode* pNode)
{
	// ---- quantization factors ----------------------------------------
	float quantScale = 1.0f;
	float quantParentScale = 1.0f;
	if (m_Mesh_quantization_Used) {
		QuantizationInfo info;
		GetQuatizationInfo(pNode, info);
		quantScale = info.meshScale;
		GetQuatizationInfo(pNode->GetParentNode(), info);
		quantParentScale = info.meshScale;
	}

	// ---- shared writers ----------------------------------------------

	// Time (sampler input) accessor. Returns its accessor index.
	auto writeTimes = [this](const std::vector<TimeValue>& frames) -> int {
		tinygltf::Accessor acc;
		acc.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
		acc.type = TINYGLTF_TYPE_SCALAR;
		acc.count = frames.size();

		tinygltf::BufferView bv;
		float* pDst = AppendBufferView<float>(bv, frames.size() * sizeof(float));

		float tMin = (float)frames[0] / m_TimeScale;
		float tMax = tMin;
		for (TimeValue frame : frames) {
			const float sec = (float)frame / m_TimeScale;
			tMin = std::min(tMin, sec);
			tMax = std::max(tMax, sec);
			*pDst++ = sec;
		}
		acc.maxValues.push_back(tMax);
		acc.minValues.push_back(tMin);

		m_model.bufferViews.push_back(bv);
		acc.bufferView = static_cast<int>(m_model.bufferViews.size() - 1);
		m_model.accessors.push_back(acc);
		return static_cast<int>(m_model.accessors.size() - 1);
	};

	// Value (sampler output) accessor. fill(float*) must write count * numComps floats. Returns its accessor index.
	auto writeOutput = [this](int type, size_t count, int numComps, auto&& fill) -> int {
		tinygltf::Accessor acc;
		acc.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
		acc.type = type;
		acc.count = count;

		tinygltf::BufferView bv;
		fill(AppendBufferView<float>(bv, count * sizeof(float) * numComps));

		m_model.bufferViews.push_back(bv);
		acc.bufferView = static_cast<int>(m_model.bufferViews.size() - 1);
		m_model.accessors.push_back(acc);
		return static_cast<int>(m_model.accessors.size() - 1);
	};

	// Sampler + channel
	auto addChannel = [this, pNode](const char* path, const char* interpolation, int inputAcc, int outputAcc) {
		tinygltf::AnimationSampler sampler;
		sampler.interpolation = interpolation;
		sampler.input = inputAcc;
		sampler.output = outputAcc;
		m_animation.samplers.push_back(sampler);

		tinygltf::AnimationChannel channel;
		channel.target_node = findNodeIndex(pNode);
		channel.target_path = path;
		channel.sampler = static_cast<int>(m_animation.samplers.size() - 1);
		m_animation.channels.push_back(channel);
	};

	auto toVector = [](const Tab<TimeValue>& tab) {
		std::vector<TimeValue> v(tab.Count());
		for (int i = 0; i < tab.Count(); ++i) v[i] = tab[i];
		return v;
	};

	// Transform of the node relative to its parent, in glTF (Y-up) space
	const bool parentIsRoot = pNode->GetParentNode()->IsRootNode();
	auto localTM = [&](TimeValue t, bool useObjTM) -> Matrix3 {
		Matrix3 tm = useObjTM ? Matrix3(pNode->GetObjTMAfterWSM(t)) : pNode->GetNodeTM(t);
		if (parentIsRoot) tm = tm * YupTM;
		else tm = tm * Inverse(pNode->GetParentTM(t));
		return tm;
	};

	// ---- node transform animation ------------------------------------
	Control* pC = pNode->GetTMController();
	if (pC && (pC->IsAnimated() || m_FullFrame)) {
		Tab<TimeValue> PosFrameList;
		Tab<TimeValue> RotFrameList;
		Tab<TimeValue> SclFrameList;

		if (m_FullFrame) {
			GetFulFrameAnimation(pNode, PosFrameList, RotFrameList, SclFrameList);
			// a single sample is not an animation
			if (PosFrameList.Count() == 1) PosFrameList.ZeroCount();
			if (RotFrameList.Count() == 1) RotFrameList.ZeroCount();
			if (SclFrameList.Count() == 1) SclFrameList.ZeroCount();
		}
		else {
			CreateKeyFrameList(pC->GetRotationController(), RotFrameList);
			pC->GetKeyTimes(PosFrameList, FOREVER, KEYAT_POSITION);
			pC->GetKeyTimes(SclFrameList, FOREVER, KEYAT_SCALE);
		}

		// keep the following binary data 4 byte aligned
		{
			UINT mod = m_BufferByteOffset % 4;
			if (mod) AppendBuffer(4 - mod);
		}

		// -- translation
		if (PosFrameList.Count() > 0) {
			std::map<TimeValue, AnimKeyInfo> keyInfo;
			if (m_CubicSplineT)
				GetXYZKeyInTanOutTanList(pC->GetPositionController(), keyInfo);
			const bool cubic = !keyInfo.empty();

#if MAX_RELEASE<=22000
			const float posScale = m_scale;
#else
			const float posScale = m_Mesh_quantization_Used ? 1.0f : m_scale;
#endif
			const std::vector<TimeValue> frames = toVector(PosFrameList);

			const int inAcc = writeTimes(frames);
			const int outAcc = writeOutput(TINYGLTF_TYPE_VEC3, frames.size() * (cubic ? 3 : 1), 3, [&](float* pData) {
				auto put = [&](const Point3& p) {
					*pData++ = p.x / quantParentScale * posScale;
					*pData++ = p.y / quantParentScale * posScale;
					*pData++ = p.z / quantParentScale * posScale;
				};

				for (TimeValue fr : frames) {
					// CUBICSPLINE layout per key: inTangent, value, outTangent
					const auto kit = keyInfo.find(fr);
					const bool haveKey = cubic && kit != keyInfo.end();
					const Point3 zero(0.0f, 0.0f, 0.0f);
					if (cubic) put((haveKey ? kit->second.inTan : zero) * YupTM);

					AffineParts parts;
					decomp_affine(localTM(fr, false), &parts);
					put(parts.t);

					if (cubic) put((haveKey ? kit->second.outTan : zero) * YupTM);
				}
			});
			addChannel("translation", cubic ? "CUBICSPLINE" : "LINEAR", inAcc, outAcc);
		}

		// -- rotation
		if (RotFrameList.Count() > 0) {
			const std::vector<TimeValue> frames = toVector(RotFrameList);

			const int inAcc = writeTimes(frames);
			const int outAcc = writeOutput(TINYGLTF_TYPE_VEC4, frames.size(), 4, [&](float* pData) {
				for (TimeValue fr : frames) {
					AffineParts parts;
					decomp_affine(localTM(fr, true), &parts);
					*pData++ = parts.q.x;
					*pData++ = parts.q.y;
					*pData++ = parts.q.z;
					*pData++ = -parts.q.w;	// Max quaternions have the opposite handedness
				}
			});
			addChannel("rotation", "LINEAR", inAcc, outAcc);
		}

		// -- scale
		if (SclFrameList.Count() > 0) {
			const std::vector<TimeValue> frames = toVector(SclFrameList);

			const int inAcc = writeTimes(frames);
			const int outAcc = writeOutput(TINYGLTF_TYPE_VEC3, frames.size(), 3, [&](float* pData) {
				for (TimeValue fr : frames) {
					AffineParts parts;
					decomp_affine(localTM(fr, false), &parts);
#if MAX_RELEASE<=22000
					*pData++ = parts.k.x / quantScale;
					*pData++ = parts.k.y / quantScale;
					*pData++ = parts.k.z / quantScale;
#else
					*pData++ = parts.k.x * quantScale / quantParentScale;
					*pData++ = parts.k.y * quantScale / quantParentScale;
					*pData++ = parts.k.z * quantScale / quantParentScale;
#endif
				}
			});
			addChannel("scale", "LINEAR", inAcc, outAcc);
		}
	}

	// ---- morph target weights ----------------------------------------
	int morphCount = 0;
	Modifier* pMorphMod = NULL;
	if (FindModifier(pNode, MR3_CLASS_ID, &pMorphMod) >= 0)
		morphCount = GetMorphTargetNum(pMorphMod);

	if (morphCount > 0) {
		std::vector<Control*> ctrlTable;
		for (int i = 0; i < 100; i++) {
			Control* pCtrl = GetMorphController(pMorphMod, i);
			if (pCtrl) ctrlTable.push_back(pCtrl);
		}

		// union of all key times of all morph channels
		std::vector<TimeValue> wFrameList;
		for (Control* p : ctrlTable) {
			for (int i = 0; i < p->NumKeys(); i++)
				wFrameList.push_back(p->GetKeyTime(i));
		}
		std::sort(wFrameList.begin(), wFrameList.end());
		wFrameList.erase(std::unique(wFrameList.begin(), wFrameList.end()), wFrameList.end());

		if (!wFrameList.empty()) {
			float weightMin = 0.0f;
			float weightMax = 0.0f;

			const int inAcc = writeTimes(wFrameList);
			const int outAcc = writeOutput(TINYGLTF_TYPE_SCALAR, wFrameList.size() * morphCount, 1, [&](float* pData) {
				for (TimeValue fr : wFrameList) {
					for (int c = 0; c < morphCount; c++) {
						float val = 0.0f;
						if (c < static_cast<int>(ctrlTable.size()))
							ctrlTable[c]->GetValue(fr, &val, FOREVER);
						*pData++ = val / 100.0f;	// Max percent -> glTF 0..1
						weightMin = std::min(weightMin, val);
						weightMax = std::max(weightMax, val);
					}
				}
			});
			m_model.accessors[outAcc].maxValues.push_back(weightMax / 100.0f);
			m_model.accessors[outAcc].minValues.push_back(weightMin / 100.0f);

			addChannel("weights", "LINEAR", inAcc, outAcc);
		}
	}

	for (int i = 0; i < pNode->NumChildren(); i++)
		CreateAnimationRec(pNode->GetChildNode(i));
}
