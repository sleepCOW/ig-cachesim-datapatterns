/*
Copyright (c) 2017, Insomniac Games
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

Redistributions of source code must retain the above copyright notice, this
list of conditions and the following disclaimer.

Redistributions in binary form must reproduce the above copyright notice, this
list of conditions and the following disclaimer in the documentation and/or
other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

// HelloWorld.cpp - the simplest possible demo example of CacheSim

#include "CacheSim/CacheSim.h"
#include "CacheSim/CacheSimData.h"

#include <stdio.h>
#include <vector>
#include <cstdint>
#include <cmath>
#include <string>
#include <cassert>
#include "windows.h"

bool ReadFile(const std::wstring& path, std::vector<uint8_t>& data)
{
    HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,          // allow others to read while we read
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr
    );

    if (h == INVALID_HANDLE_VALUE)
        return false;

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size))
    {
        CloseHandle(h);
        return false;
    }

    if (size.QuadPart < 0)
    {
        CloseHandle(h);
        return false;
    }

    // vector size is size_t; guard for very large files on 32-bit
    if (static_cast<unsigned long long>(size.QuadPart) > static_cast<unsigned long long>(SIZE_MAX))
    {
        CloseHandle(h);
        return false;
    }

    //data.reserve((size_t)size.QuadPart);
    // If the file shrank while reading, trim the buffer
    data.resize((size_t)size.QuadPart);

    size_t total = 0;
    while (total < size.QuadPart)
    {
        DWORD toRead = (DWORD)min(size.QuadPart - total, 1u << 20); // read up to 1MB chunk
        DWORD read = 0;

        if (!ReadFile(h, data.data() + total, toRead, &read, nullptr))
        {
            CloseHandle(h);
            return false;
        }

        if (read == 0) // EOF unexpectedly
            break;

        total += read;
    }

    CloseHandle(h);

    return true;
}

int main(int argc, char* argv[])
{
    std::vector<uint8_t> file_data;

    bool bFileRead = ReadFile(L"C:\\Users\\User\\Projects\\ig-cachesim-datapatterns\\build\\bin\\Debug\\HelloWorldExample_1767178665.csim", 
                              file_data);

    if (!bFileRead)
    {
        printf("File couldn't be read");
        return -1;
    }

    if (file_data.size() < sizeof(CacheSim::SerializedHeader))
    {
        printf("CacheSim header is too small, wrong file or corruption");
        return -1;
    }

    CacheSim::SerializedHeader* Header = (CacheSim::SerializedHeader*)file_data.data();
    assert(Header->m_Version == CacheSim::kCurrentVersion);
    assert(Header->m_Version == CacheSim::kMagic);

    printf("Magic = %#x, Version = %#x\n", Header->m_Magic, Header->m_Version);

    return 0;
}
