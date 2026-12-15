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
#include <AssetManagement/iassetmanager.h>
#include <AssetManagement/AssetUser.h>

using namespace MaxSDK::AssetManagement;
//----------------------------------------------------------
//----------------------------------------------------------
void glTFExporter_Core::CreateImageBuffer(void)
{
	for (auto& image : m_model.images) {
		tstring fname = StringToWString(image.uri.c_str());
		if (!PathFileExists(fname.c_str())) {
			// fallback: getting path from assetmanager
			AssetUser asset = IAssetManager::GetInstance()->GetAsset(TSTR(fname.c_str()), AssetType::kBitmapAsset);
			MSTR str(fname.c_str());
			asset.GetFullFilePath(str);
			fname = str.data();
		}

		FILE* pFp = nullptr;
		errno_t err = _wfopen_s(&pFp, fname.c_str(), L"rb");
		if (err || !pFp) 
			continue;

		_fseeki64(pFp, 0, SEEK_END);
		const long long size = _ftelli64(pFp);
		_fseeki64(pFp, 0, SEEK_SET);

		if (size <= 0) { 
			fclose(pFp); 
			continue; 
		}

		std::vector<char> buf(static_cast<size_t>(size));
		const size_t read = fread(buf.data(), 1, buf.size(), pFp);
		fclose(pFp);
		if (read != buf.size()) 
			continue;

		tinygltf::BufferView bfView;
		bfView.buffer = 0;
		// keep every following bufferView 4 byte aligned (accessor offsets must be multiples of the component size)
		{
			const size_t mod = static_cast<size_t>(m_BufferByteOffset) % 4;
			if (mod) AppendBuffer(4 - mod);
		}

		uint8_t* pDst = AppendBufferView<uint8_t>(bfView, buf.size());
		memcpy(pDst, buf.data(), buf.size());

		m_model.bufferViews.push_back(bfView);
		image.bufferView = static_cast<int>(m_model.bufferViews.size() - 1);

		const size_t dot = fname.find_last_of(L'.');
		const std::string ext = (dot == tstring::npos) ? std::string() : WStringToString(fname.substr(dot + 1));
		const char* mime = MimeTypes::getType(ext.c_str());
		image.mimeType = mime ? mime : "";	// getType() returns nullptr for unknown extensions, std::string from nullptr is UB
		image.uri.clear();
	}
}

//----------------------------------------------------------
// Create Base64 string from image file
//----------------------------------------------------------
tstring GetURILFromFile(std::string& f)
{
	tstring fname(StringToWString(f.c_str()));

	if (!PathFileExists(fname.c_str())) {
		MaxSDK::AssetManagement::AssetUser asset = MaxSDK::AssetManagement::IAssetManager::GetInstance()->GetAsset(TSTR(fname.c_str()), MaxSDK::AssetManagement::AssetType::kBitmapAsset);
		MSTR str(fname.c_str());
		asset.GetFullFilePath(str);
		fname = str;
	}

	struct _stat stbuf;
	_wstat(fname.c_str(), &stbuf);

	int size = stbuf.st_size;

	FILE* pFp = nullptr;
	errno_t err = _tfopen_s(&pFp, fname.c_str(), _T("rb"));
	if (err != 0 || pFp == nullptr ) return tstring(_T(""));

	unsigned char *data = (unsigned char*)malloc(size);
	if (data == nullptr) return tstring(_T(""));
	
	fread(data, sizeof(unsigned char), size, pFp);
	fclose(pFp);

	std::string str;
	base64_encode(data, size, str);

	// free memory, would leak otherwise
	free(data);

	return StringToWString(str.c_str());
}

static char encoding_table[] = { 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H',
								'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P',
								'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X',
								'Y', 'Z', 'a', 'b', 'c', 'd', 'e', 'f',
								'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n',
								'o', 'p', 'q', 'r', 's', 't', 'u', 'v',
								'w', 'x', 'y', 'z', '0', '1', '2', '3',
								'4', '5', '6', '7', '8', '9', '+', '/' };
static char *decoding_table = NULL;
static int mod_table[] = { 0, 2, 1 };

//----------------------------------------------------------
// Encode Base64 string from binary code
//----------------------------------------------------------
int base64_encode(const unsigned char *data, int size, std::string &ret)
{

	int output_length = 4 * ((size + 2) / 3);

	ret.resize(output_length);

	for (int i = 0, j = 0; i < size;) {

		uint32_t octet_a = i < size ? (unsigned char)data[i++] : 0;
		uint32_t octet_b = i < size ? (unsigned char)data[i++] : 0;
		uint32_t octet_c = i < size ? (unsigned char)data[i++] : 0;

		uint32_t triple = (octet_a << 0x10) + (octet_b << 0x08) + octet_c;

		ret[j++] = encoding_table[(triple >> 3 * 6) & 0x3F];
		ret[j++] = encoding_table[(triple >> 2 * 6) & 0x3F];
		ret[j++] = encoding_table[(triple >> 1 * 6) & 0x3F];
		ret[j++] = encoding_table[(triple >> 0 * 6) & 0x3F];
	}

	for (int i = 0; i < mod_table[size % 3]; i++)
		ret[output_length - 1 - i] = '=';

	return output_length;
}
