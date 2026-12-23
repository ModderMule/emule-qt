#!/usr/bin/env python3
"""Generate per-test Visual Studio vcxproj files and update the solution.

Tests, their extra sources, include dirs, libs and Widgets use come from tests/CMakeLists.txt
(emule_add_test / target_include_directories / target_link_libraries). GUI and daemon sources
listed there are linked from emulegui.lib / emuledaemon.lib. TEST_EXTRAS adds what CMake
can't say in MSBuild terms (defines, .sln deps, solution folder). A project's existing GUID is kept.

Each test has its own IntDir (debug\\<name>\\): a parallel .sln build must not share objects,
PDB and Qt work files. The exes stay together in debug\\.

No args: writes every changed tests/vs project; the .sln gains missing tests and loses
tests no longer in CMake. Other .sln projects are never touched.
--only tst_A tst_B: just these tests.
--check: list what would change, write nothing (exit 1 on drift).
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from dataclasses import dataclass, replace
import uuid
import textwrap

PROJECT_ROOT = os.path.normpath(os.path.join(os.path.dirname(__file__), ".."))
TESTS_DIR = os.path.join(PROJECT_ROOT, "tests")
VS_DIR = os.path.join(TESTS_DIR, "vs")
SLN_PATH = os.path.join(PROJECT_ROOT, "src", "eMuleQt.sln")

# Namespace UUID for deterministic GUID generation
NAMESPACE = uuid.UUID("6ba7b810-9dad-11d1-80b4-00c04fd430c8")  # URL namespace

# Known project GUIDs from the solution
EMULECORE_GUID = "{AB94E5C4-E1F3-31B4-BA89-325740E6BE5B}"
EMULEIPC_GUID = "{FBDFD081-D65F-39D9-8A1C-72045318CC5B}"
EMULEUSENET_GUID = "{1BDD4987-DC42-5349-9E57-C6E045319FE7}"
EMULEINDEXER_GUID = "{3F2A6C41-9D18-4B77-A5E4-6B0C1D2E8A73}"
EMULEBT_GUID = "{EFB1FFAF-37F7-57F7-B433-11426F819533}"
EMULEED3K_GUID = "{1C170FEE-EBD2-54F0-9048-AA6C9F7FE73A}"
EMULEGUI_GUID = "{9BFF97AA-B30E-5651-B1EF-08AEEAFBBE84}"
EMULEDAEMON_GUID = "{B624B84F-0498-526A-A8D5-64623EB67EF3}"
SPECIALDLP_GUID = "{3A9EE43B-4961-4F30-A565-A48EB043B6C4}"
EMULEQT_MCP_GUID = "{3F250015-8D8C-5B5A-9D6F-9DBA63092320}"
EMULEQT_UPDATER_GUID = "{0F06CD43-CBCD-4E5D-A90A-B3A4028B2A92}"
VS_CPP_PROJECT_TYPE = "{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}"
VS_FOLDER_TYPE = "{2150E333-8FDC-42A3-9474-1A3956D46DE8}"
TESTS_FOLDER_GUID = "{E0A0B5F0-0001-0001-0001-000000000001}"


def make_guid(name: str) -> str:
    return "{" + str(uuid.uuid5(NAMESPACE, f"emuleqt-test-{name}")).upper() + "}"


VCXPROJ_TEMPLATE = textwrap.dedent("""\
    <?xml version="1.0" encoding="utf-8"?>
    <Project DefaultTargets="Build" xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
      <ItemGroup Label="ProjectConfigurations">
        <ProjectConfiguration Include="Release|x64">
          <Configuration>Release</Configuration>
          <Platform>x64</Platform>
        </ProjectConfiguration>
        <ProjectConfiguration Include="Debug|x64">
          <Configuration>Debug</Configuration>
          <Platform>x64</Platform>
        </ProjectConfiguration>
      </ItemGroup>
      <PropertyGroup Label="Globals">
        <ProjectGuid>{guid}</ProjectGuid>
        <RootNamespace>{name}</RootNamespace>
        <Keyword>QtVS_v304</Keyword>
        <WindowsTargetPlatformVersion>10.0.26100.0</WindowsTargetPlatformVersion>
        <WindowsTargetPlatformMinVersion>10.0.26100.0</WindowsTargetPlatformMinVersion>
        <QtMsBuild Condition="'$(QtMsBuild)'=='' OR !Exists('$(QtMsBuild)\\qt.targets')">$(MSBuildProjectDirectory)\\QtMsBuild</QtMsBuild>
      </PropertyGroup>
      <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.Default.props" />
      <PropertyGroup Condition="'$(Configuration)|$(Platform)'=='Release|x64'" Label="Configuration">
        <PlatformToolset>v145</PlatformToolset>
        <OutputDirectory>release\\</OutputDirectory>
        <ATLMinimizesCRunTimeLibraryUsage>false</ATLMinimizesCRunTimeLibraryUsage>
        <CharacterSet>NotSet</CharacterSet>
        <ConfigurationType>Application</ConfigurationType>
        <IntermediateDirectory>release\\{name}\\</IntermediateDirectory>
        <PrimaryOutput>{name}</PrimaryOutput>
      </PropertyGroup>
      <PropertyGroup Condition="'$(Configuration)|$(Platform)'=='Debug|x64'" Label="Configuration">
        <PlatformToolset>v145</PlatformToolset>
        <OutputDirectory>debug\\</OutputDirectory>
        <ATLMinimizesCRunTimeLibraryUsage>false</ATLMinimizesCRunTimeLibraryUsage>
        <CharacterSet>NotSet</CharacterSet>
        <ConfigurationType>Application</ConfigurationType>
        <IntermediateDirectory>debug\\{name}\\</IntermediateDirectory>
        <PrimaryOutput>{name}</PrimaryOutput>
      </PropertyGroup>
      <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.props" />
      <Import Project="$(QtMsBuild)\\qt_defaults.props" Condition="Exists('$(QtMsBuild)\\qt_defaults.props')" />
      <Import Project="..\\..\\QtVersion.props" />
      <PropertyGroup Label="QtSettings" Condition="'$(Configuration)|$(Platform)'=='Release|x64'">
        <QtModules>{qt_modules}</QtModules>
      </PropertyGroup>
      <PropertyGroup Label="QtSettings" Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">
        <QtModules>{qt_modules}</QtModules>
      </PropertyGroup>
      <Target Name="QtMsBuildNotFound" BeforeTargets="CustomBuild;ClCompile" Condition="!Exists('$(QtMsBuild)\\qt.targets') OR !Exists('$(QtMsBuild)\\Qt.props')">
        <Message Importance="High" Text="QtMsBuild: could not locate qt.targets, qt.props; project may not build correctly." />
      </Target>
      <ImportGroup Label="ExtensionSettings" />
      <ImportGroup Condition="'$(Configuration)|$(Platform)'=='Release|x64'" Label="PropertySheets">
        <Import Project="$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props" Condition="exists('$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props')" />
        <Import Project="$(QtMsBuild)\\Qt.props" />
      </ImportGroup>
      <ImportGroup Condition="'$(Configuration)|$(Platform)'=='Debug|x64'" Label="PropertySheets">
        <Import Project="$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props" Condition="exists('$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props')" />
        <Import Project="$(QtMsBuild)\\Qt.props" />
      </ImportGroup>
      <PropertyGroup Label="UserMacros" />
      <PropertyGroup>
        <OutDir Condition="'$(Configuration)|$(Platform)'=='Release|x64'">release\\</OutDir>
        <IntDir Condition="'$(Configuration)|$(Platform)'=='Release|x64'">release\\{name}\\</IntDir>
        <TargetName Condition="'$(Configuration)|$(Platform)'=='Release|x64'">{name}</TargetName>
        <IgnoreImportLibrary Condition="'$(Configuration)|$(Platform)'=='Release|x64'">true</IgnoreImportLibrary>
        <LinkIncremental Condition="'$(Configuration)|$(Platform)'=='Release|x64'">false</LinkIncremental>
        <OutDir Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">debug\\</OutDir>
        <IntDir Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">debug\\{name}\\</IntDir>
        <TargetName Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">{name}</TargetName>
        <IgnoreImportLibrary Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">true</IgnoreImportLibrary>
        <LinkIncremental Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">$(EmuleTestPdb)</LinkIncremental>
      </PropertyGroup>
      <ItemDefinitionGroup Condition="'$(Configuration)|$(Platform)'=='Release|x64'">
        <ClCompile>
          <AdditionalIncludeDirectories>{includes}..;..\\..\\src;..\\..\\src\\core;..\\..\\external\\specialdlp\\include;..\\..\\src\\core\\GeneratedFiles\\enodemeta_proto;..\\..\\src\\ipc;..\\..\\src\\usenet;..\\..\\src\\indexer;..\\..\\src\\vcpkg_installed\\x64-windows\\include;..\\..\\src\\vcpkg_installed\\x64-windows\\include\\miniupnpc;$(IntDir);%(AdditionalIncludeDirectories)</AdditionalIncludeDirectories>
          <AdditionalOptions>-Zc:rvalueCast -Zc:inline -Zc:strictStrings -Zc:throwingNew -permissive- -Zc:__cplusplus -Zc:externConstexpr -utf-8 -w34100 -w34189 -w44996 -w44456 -w44457 -w44458{bigobj} %(AdditionalOptions)</AdditionalOptions>
          <AssemblerListingLocation>$(IntDir)</AssemblerListingLocation>
          <BrowseInformation>false</BrowseInformation>
          <DebugInformationFormat>None</DebugInformationFormat>
          <DisableSpecificWarnings>4577;4467;%(DisableSpecificWarnings)</DisableSpecificWarnings>
          <ExceptionHandling>Sync</ExceptionHandling>
          <LanguageStandard>stdcpplatest</LanguageStandard>
          <ObjectFileName>$(IntDir)</ObjectFileName>
          <Optimization>MaxSpeed</Optimization>
          <PreprocessorDefinitions>{defines}$(EmuleBtDefines)$(EmuleHosterJdDefines)$(EmuleEd3kDefines)$(EmuleQuicDefines)_CONSOLE;UNICODE;_UNICODE;WIN32;_ENABLE_EXTENDED_ALIGNED_STORAGE;WIN64;NOMINMAX;WIN32_LEAN_AND_MEAN;NDEBUG;QT_NO_DEBUG;EMULE_TEST_DATA_DIR=../../tests/data/;EMULE_PROJECT_DATA_DIR=../../data/;%(PreprocessorDefinitions)</PreprocessorDefinitions>
          <PreprocessToFile>false</PreprocessToFile>
          <ProgramDataBaseFileName>
          </ProgramDataBaseFileName>
          <RuntimeLibrary>MultiThreadedDLL</RuntimeLibrary>
          <SuppressStartupBanner>true</SuppressStartupBanner>
          <TreatWChar_tAsBuiltInType>true</TreatWChar_tAsBuiltInType>
          <UseFullPaths>false</UseFullPaths>
          <WarningLevel>Level3</WarningLevel>
          <MultiProcessorCompilation>true</MultiProcessorCompilation>
        </ClCompile>
        <Link>
          <AdditionalDependencies>{libs}emuleusenet.lib;emuleindexer.lib;emulecore.lib;rapidyenc.lib;par2-turbo.lib;gf16.lib;hasher.lib;emuleipc.lib;$(EmuleQuicLibs)libssl.lib;libcrypto.lib;z.lib;miniupnpc.lib;yaml-cpp.lib;archive.lib;maxminddb.lib;ws2_32.lib;iphlpapi.lib;$(QTDIR)\\lib\\Qt6HttpServer.lib;%(AdditionalDependencies)</AdditionalDependencies>
          <AdditionalLibraryDirectories>..\\..\\bin\\$(Configuration);..\\..\\src\\vcpkg_installed\\x64-windows\\lib;%(AdditionalLibraryDirectories)</AdditionalLibraryDirectories>
          <AdditionalOptions>"/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' publicKeyToken='6595b64144ccf1df' language='*' processorArchitecture='*'" %(AdditionalOptions)</AdditionalOptions>
          <DataExecutionPrevention>true</DataExecutionPrevention>
          <EnableCOMDATFolding>true</EnableCOMDATFolding>
          <GenerateDebugInformation>false</GenerateDebugInformation>
          <IgnoreImportLibrary>true</IgnoreImportLibrary>
          <LinkIncremental>false</LinkIncremental>
          <OptimizeReferences>true</OptimizeReferences>
          <OutputFile>$(OutDir)\\{name}.exe</OutputFile>
          <RandomizedBaseAddress>true</RandomizedBaseAddress>
          <SubSystem>Console</SubSystem>
          <SuppressStartupBanner>true</SuppressStartupBanner>
        </Link>
        <Midl>
          <DefaultCharType>Unsigned</DefaultCharType>
          <EnableErrorChecks>None</EnableErrorChecks>
          <WarningLevel>0</WarningLevel>
        </Midl>
        <ResourceCompile>
          <PreprocessorDefinitions>{defines}$(EmuleBtDefines)$(EmuleHosterJdDefines)$(EmuleEd3kDefines)$(EmuleQuicDefines)_CONSOLE;UNICODE;_UNICODE;WIN32;_ENABLE_EXTENDED_ALIGNED_STORAGE;WIN64;NOMINMAX;WIN32_LEAN_AND_MEAN;NDEBUG;QT_NO_DEBUG;%(PreprocessorDefinitions)</PreprocessorDefinitions>
        </ResourceCompile>
        <QtMoc>
          <CompilerFlavor>msvc</CompilerFlavor>
          <Include>$(IntDir)moc_predefs.h</Include>
          <ExecutionDescription>Moc'ing %(Identity)...</ExecutionDescription>
          <DynamicSource>output</DynamicSource>
          <QtMocDir>$(IntDir)</QtMocDir>
          <QtMocFileName>%(Filename).moc</QtMocFileName>
        </QtMoc>
      </ItemDefinitionGroup>
      <ItemDefinitionGroup Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">
        <ClCompile>
          <AdditionalIncludeDirectories>{includes}..;..\\..\\src;..\\..\\src\\core;..\\..\\external\\specialdlp\\include;..\\..\\src\\core\\GeneratedFiles\\enodemeta_proto;..\\..\\src\\ipc;..\\..\\src\\usenet;..\\..\\src\\indexer;..\\..\\src\\vcpkg_installed\\x64-windows\\include;..\\..\\src\\vcpkg_installed\\x64-windows\\include\\miniupnpc;$(IntDir);%(AdditionalIncludeDirectories)</AdditionalIncludeDirectories>
          <AdditionalOptions>-Zc:rvalueCast -Zc:inline -Zc:strictStrings -Zc:throwingNew -permissive- -Zc:__cplusplus -Zc:externConstexpr -utf-8 -w34100 -w34189 -w44996 -w44456 -w44457 -w44458{bigobj} %(AdditionalOptions)</AdditionalOptions>
          <AssemblerListingLocation>$(IntDir)</AssemblerListingLocation>
          <BrowseInformation>false</BrowseInformation>
          <DebugInformationFormat>ProgramDatabase</DebugInformationFormat>
          <DisableSpecificWarnings>4577;4467;%(DisableSpecificWarnings)</DisableSpecificWarnings>
          <ExceptionHandling>Sync</ExceptionHandling>
          <LanguageStandard>stdcpplatest</LanguageStandard>
          <ObjectFileName>$(IntDir)</ObjectFileName>
          <Optimization>Disabled</Optimization>
          <PreprocessorDefinitions>{defines}$(EmuleBtDefines)$(EmuleHosterJdDefines)$(EmuleEd3kDefines)$(EmuleQuicDefines)_CONSOLE;UNICODE;_UNICODE;WIN32;_ENABLE_EXTENDED_ALIGNED_STORAGE;WIN64;NOMINMAX;WIN32_LEAN_AND_MEAN;EMULE_TEST_DATA_DIR=../../tests/data/;EMULE_PROJECT_DATA_DIR=../../data/;_DEBUG;%(PreprocessorDefinitions)</PreprocessorDefinitions>
          <PreprocessToFile>false</PreprocessToFile>
          <RuntimeLibrary>MultiThreadedDebugDLL</RuntimeLibrary>
          <SuppressStartupBanner>true</SuppressStartupBanner>
          <TreatWChar_tAsBuiltInType>true</TreatWChar_tAsBuiltInType>
          <UseFullPaths>false</UseFullPaths>
          <WarningLevel>Level3</WarningLevel>
          <MultiProcessorCompilation>true</MultiProcessorCompilation>
        </ClCompile>
        <Link>
          <AdditionalDependencies>{libs}emuleusenet.lib;emuleindexer.lib;emulecore.lib;rapidyenc.lib;par2-turbo.lib;gf16.lib;hasher.lib;emuleipc.lib;$(EmuleQuicLibs)libssl.lib;libcrypto.lib;zd.lib;miniupnpc.lib;yaml-cppd.lib;archive.lib;maxminddbd.lib;ws2_32.lib;iphlpapi.lib;$(QTDIR)\\lib\\Qt6HttpServerd.lib;%(AdditionalDependencies)</AdditionalDependencies>
          <AdditionalLibraryDirectories>..\\..\\bin\\$(Configuration);..\\..\\src\\vcpkg_installed\\x64-windows\\debug\\lib;..\\..\\src\\vcpkg_installed\\x64-windows\\lib;%(AdditionalLibraryDirectories)</AdditionalLibraryDirectories>
          <AdditionalOptions>"/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' publicKeyToken='6595b64144ccf1df' language='*' processorArchitecture='*'" %(AdditionalOptions)</AdditionalOptions>
          <DataExecutionPrevention>true</DataExecutionPrevention>
          <GenerateDebugInformation>$(EmuleTestPdb)</GenerateDebugInformation>
          <IgnoreImportLibrary>true</IgnoreImportLibrary>
          <OutputFile>$(OutDir)\\{name}.exe</OutputFile>
          <RandomizedBaseAddress>true</RandomizedBaseAddress>
          <SubSystem>Console</SubSystem>
          <SuppressStartupBanner>true</SuppressStartupBanner>
        </Link>
        <Midl>
          <DefaultCharType>Unsigned</DefaultCharType>
          <EnableErrorChecks>None</EnableErrorChecks>
          <WarningLevel>0</WarningLevel>
        </Midl>
        <ResourceCompile>
          <PreprocessorDefinitions>{defines}$(EmuleBtDefines)$(EmuleHosterJdDefines)$(EmuleEd3kDefines)$(EmuleQuicDefines)_CONSOLE;UNICODE;_UNICODE;WIN32;_ENABLE_EXTENDED_ALIGNED_STORAGE;WIN64;NOMINMAX;WIN32_LEAN_AND_MEAN;_DEBUG;%(PreprocessorDefinitions)</PreprocessorDefinitions>
        </ResourceCompile>
        <QtMoc>
          <CompilerFlavor>msvc</CompilerFlavor>
          <Include>$(IntDir)moc_predefs.h</Include>
          <ExecutionDescription>Moc'ing %(Identity)...</ExecutionDescription>
          <DynamicSource>output</DynamicSource>
          <QtMocDir>$(IntDir)</QtMocDir>
          <QtMocFileName>%(Filename).moc</QtMocFileName>
        </QtMoc>
      </ItemDefinitionGroup>
      <ItemGroup>
        <ClCompile Include="..\\{name}.cpp" />{sources}
      </ItemGroup>
      <ItemGroup>
        <CustomBuild Include="..\\{name}.cpp.moc.cbt">
          <FileType>Document</FileType>
          <Command Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">"$(QTDIR)\\bin\\moc.exe" "..\\{name}.cpp" -o "$(IntDir){name}.moc" --include "$(IntDir)moc_predefs.h"{moc_defines} -I".." -I"../../src/core" -I"../../src/ipc" -I"$(QTDIR)/include" -I"$(QTDIR)/include/QtCore" -I"$(QTDIR)/include/QtTest" -I"$(QTDIR)/include/QtNetwork" -I"$(QTDIR)/include/QtGui"</Command>
          <Command Condition="'$(Configuration)|$(Platform)'=='Release|x64'">"$(QTDIR)\\bin\\moc.exe" "..\\{name}.cpp" -o "$(IntDir){name}.moc" --include "$(IntDir)moc_predefs.h"{moc_defines} -I".." -I"../../src/core" -I"../../src/ipc" -I"$(QTDIR)/include" -I"$(QTDIR)/include/QtCore" -I"$(QTDIR)/include/QtTest" -I"$(QTDIR)/include/QtNetwork" -I"$(QTDIR)/include/QtGui"</Command>
          <Message Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">Moc'ing {name}.cpp...</Message>
          <Message Condition="'$(Configuration)|$(Platform)'=='Release|x64'">Moc'ing {name}.cpp...</Message>
          <Outputs Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">$(IntDir){name}.moc;%(Outputs)</Outputs>
          <Outputs Condition="'$(Configuration)|$(Platform)'=='Release|x64'">$(IntDir){name}.moc;%(Outputs)</Outputs>
          <AdditionalInputs Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">..\\{name}.cpp;%(AdditionalInputs)</AdditionalInputs>
          <AdditionalInputs Condition="'$(Configuration)|$(Platform)'=='Release|x64'">..\\{name}.cpp;%(AdditionalInputs)</AdditionalInputs>
        </CustomBuild>
      </ItemGroup>
      <ItemGroup>
        <CustomBuild Include="debug\\moc_predefs.h.cbt">
          <FileType>Document</FileType>
          <AdditionalInputs Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">$(QTDIR)\\mkspecs\\features\\data\\dummy.cpp;%(AdditionalInputs)</AdditionalInputs>
          <Command Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">cl -Bx"$(QTDIR)\\bin\\qmake.exe" -nologo -Zc:wchar_t -FS -Zc:rvalueCast -Zc:inline -Zc:strictStrings -Zc:throwingNew -permissive- -Zc:__cplusplus -Zc:externConstexpr -Zi -MDd -std:c++latest -utf-8 -W3 -w34100 -w34189 -w44996 -w44456 -w44457 -w44458 -wd4577 -wd4467 -E $(QTDIR)\\mkspecs\\features\\data\\dummy.cpp 2&gt;NUL &gt;$(IntDir)\\moc_predefs.h</Command>
          <Message Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">Generate moc_predefs.h</Message>
          <Outputs Condition="'$(Configuration)|$(Platform)'=='Debug|x64'">$(IntDir)\\moc_predefs.h;%(Outputs)</Outputs>
        </CustomBuild>
        <CustomBuild Include="release\\moc_predefs.h.cbt">
          <FileType>Document</FileType>
          <AdditionalInputs Condition="'$(Configuration)|$(Platform)'=='Release|x64'">$(QTDIR)\\mkspecs\\features\\data\\dummy.cpp;%(AdditionalInputs)</AdditionalInputs>
          <Command Condition="'$(Configuration)|$(Platform)'=='Release|x64'">cl -Bx"$(QTDIR)\\bin\\qmake.exe" -nologo -Zc:wchar_t -FS -Zc:rvalueCast -Zc:inline -Zc:strictStrings -Zc:throwingNew -permissive- -Zc:__cplusplus -Zc:externConstexpr -O2 -MD -std:c++latest -utf-8 -W3 -w34100 -w34189 -w44996 -w44456 -w44457 -w44458 -wd4577 -wd4467 -E $(QTDIR)\\mkspecs\\features\\data\\dummy.cpp 2&gt;NUL &gt;$(IntDir)\\moc_predefs.h</Command>
          <Message Condition="'$(Configuration)|$(Platform)'=='Release|x64'">Generate moc_predefs.h</Message>
          <Outputs Condition="'$(Configuration)|$(Platform)'=='Release|x64'">$(IntDir)\\moc_predefs.h;%(Outputs)</Outputs>
        </CustomBuild>
      </ItemGroup>
      <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.targets" />
      <Import Project="$(QtMsBuild)\\qt.targets" Condition="Exists('$(QtMsBuild)\\qt.targets')" />
      <ImportGroup Label="ExtensionTargets" />
    </Project>
""")


DEFAULT_QT_MODULES = "core;network;testlib;gui;multimedia;websockets;httpserver;concurrent;sql;protobuf"


@dataclass(frozen=True)
class TestExtras:
    """What a test needs beyond the default template. Mirrors its tests/CMakeLists.txt entry.
    Paths are repo-relative with '/'."""
    includes: tuple[str, ...] = ()
    defines: str = ""              # MSBuild macros/defines, ';'-terminated
    libs: str = ""                 # ';'-terminated
    sources: tuple[str, ...] = ()  # extra .cpp compiled into the test; Q_OBJECT headers moc'd
    widgets: bool = False
    deps: tuple[str, ...] = ()     # extra project GUIDs the test depends on in the .sln
    folder: str | None = None      # solution sub-folder under Tests


# BitTorrent (libtorrent) and the ed3k torrent join. $(EmuleBt*) / $(EmuleEd3k*) come from
# QtVersion.props, the same switches emulecored uses.
BT_INCLUDES = ("src/bt",)
BT_LIBS = "$(EmuleBtLibs)"

# eMule::Usenet: its headers and tests look at the PAR2 switches (CMake: emule_par2)
PAR2_DEFINES = ("EMULE_HAVE_PAR2=1;HAVE_CONFIG_H;PARPAR_ENABLE_HASHER_MD5CRC;PARPAR_INVERT_SUPPORT;"
                "PARPAR_SLIM_GF16;")

# ed3k tests: need EmuleEd3k (libs/packmule + cargo), like emuleed3k itself. emuleed3k
# links emulebt (when on) and the usenet join, so the same libs as emulecored.
ED3K_EXTRAS = TestExtras(
    includes=BT_INCLUDES + ("src/ed3k", "libs/packmule/crates/packmule-ffi/include"),
    defines=PAR2_DEFINES,
    libs="$(EmuleEd3kLibs)" + BT_LIBS,
    deps=(EMULEBT_GUID, EMULEED3K_GUID), folder="Ed3k")

# Only what tests/CMakeLists.txt can't give: paths of built files, .sln deps and folders.
# Sources, include dirs and module libs need no entry here.
CORED = "EMULECORED_PATH=../../bin/$(Configuration)/emulecored.exe;"
# over MSVC's 2^16 sections (C1128); CMake sets /bigobj for them too
BIGOBJ_TESTS = {"tst_Ed3kHoster"}

TEST_EXTRAS: dict[str, TestExtras] = {
    # loads the real specialdlp.dll from the build tree (CMake: $<TARGET_FILE:specialdlp>)
    "tst_Dlp": TestExtras(defines='SPECIALDLP_LIB_PATH="../../../bin/$(Configuration)/specialdlp.dll";',
                          deps=(SPECIALDLP_GUID,)),
    # runs the built updater exe; relative to the bin\\<Config> run dir like the data dirs
    "tst_Updater": TestExtras(defines="EMULEQT_UPDATER_PATH=../../bin/$(Configuration)/emuleqt-updater.exe;",
                              deps=(EMULEQT_UPDATER_GUID,), folder="Daemon"),
    "tst_AutoUpdater": TestExtras(folder="Daemon"),
    "tst_EnodeMeta": TestExtras(defines='ENODEMETA_TESTDATA="../../external/enodemeta/testdata";'),
    "tst_WebServer": TestExtras(defines='EMULE_MCP_BRIDGE_PATH="../../bin/$(Configuration)/emuleqt-mcp.exe";',
                                deps=(EMULEQT_MCP_GUID,)),
    "tst_Ed3kCandidatesLive": TestExtras(defines=CORED),
    "tst_Ed3kEd2kJoinLive": TestExtras(defines=CORED),
    # runs 3 emulecored over IPC + REST; no ed3k lib of its own
    "tst_Ed3kLiveStreamLive": TestExtras(defines=CORED, folder="Ed3k"),
    "tst_Ed3kTorrentJoin": TestExtras(folder="BitTorrent"),
    "tst_TorrentLinks": TestExtras(folder="BitTorrent"),
    "tst_TorrentListModel": TestExtras(folder="BitTorrent"),
    "tst_TorrentDetailsGui": TestExtras(folder="BitTorrent"),
}
# need a module the .sln does not build: lockerup (CMake EMULE_HOSTER_UPLOAD)
NOT_IN_SLN = {"tst_HosterUpload"}
NO_EXTRAS = TestExtras()


@dataclass(frozen=True)
class CMakeTest:
    """One emule_add_test() with what tests/CMakeLists.txt adds to it. Repo-relative '/' paths."""
    sources: tuple[str, ...] = ()   # besides tests/<name>.cpp
    includes: tuple[str, ...] = ()
    widgets: bool = False
    libs: tuple[str, ...] = ()      # LIBRARIES + target_link_libraries, as written


CMAKE_LISTS = os.path.join(TESTS_DIR, "CMakeLists.txt")


def cmake_commands(text: str):
    """(command, [args]) for every call in a CMake file; comments and quotes handled."""
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "#":
            i = text.find("\n", i)
            i = n if i < 0 else i
            continue
        m = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)\s*\(").match(text, i)
        if not m or (i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_")):
            i += 1
            continue
        args, cur, depth, j = [], "", 1, m.end()
        while j < n and depth:
            ch = text[j]
            if ch == '"':
                k = j + 1
                while k < n and text[k] != '"':
                    k += 2 if text[k] == "\\" else 1
                cur += text[j + 1:k]
                j = k + 1
                continue
            if ch == "#":
                j = text.find("\n", j)
                j = n if j < 0 else j
                continue
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if not depth:
                    break
            if ch.isspace() and depth == 1:
                if cur:
                    args.append(cur)
                cur = ""
            else:
                cur += ch
            j += 1
        if cur:
            args.append(cur)
        yield m.group(1).lower(), args
        i = j + 1


def cmake_path(arg: str) -> str | None:
    """Repo-relative path of a CMake path argument; None if it's a variable we can't resolve."""
    arg = arg.replace("${CMAKE_SOURCE_DIR}/", "").replace("${PROJECT_SOURCE_DIR}/", "")
    if arg.startswith("${CMAKE_CURRENT_SOURCE_DIR}"):
        arg = "tests" + arg[len("${CMAKE_CURRENT_SOURCE_DIR}"):]
    elif "$" in arg:
        return None
    elif not arg.startswith(("src/", "libs/", "resources/", "external/", "tests")):
        arg = "tests/" + arg
    return os.path.normpath(arg).replace(os.sep, "/")


def parse_cmake_tests(path: str = CMAKE_LISTS) -> dict[str, CMakeTest]:
    with open(path, encoding="utf-8") as f:
        text = f.read()
    found: dict[str, dict] = {}
    for cmd, args in cmake_commands(text):
        if cmd == "emule_add_test" and args and args[0].startswith("tst_"):
            name, srcs, mode = args[0], [], None
            for a in args[1:]:
                if a in ("SOURCES", "LIBRARIES", "FOLDER"):
                    mode = a
                elif mode == "SOURCES":
                    p = cmake_path(a)
                    if p and p != f"tests/{name}.cpp" and not p.endswith(".h"):
                        srcs.append(p)
                elif mode == "LIBRARIES":
                    found.setdefault(name, {}).setdefault("libs", []).append(a)
            t = found.setdefault(name, {})
            t["sources"] = srcs
        elif cmd in ("target_include_directories", "target_link_libraries", "target_sources") \
                and args and args[0] in found:
            t = found[args[0]]
            vals = [a for a in args[1:] if a not in ("PRIVATE", "PUBLIC", "INTERFACE")]
            if cmd == "target_link_libraries":
                t.setdefault("libs", []).extend(vals)
            elif cmd == "target_sources":
                t["sources"] += [p for p in map(cmake_path, vals) if p and not p.endswith(".h")]
            else:
                t.setdefault("includes", []).extend(
                    p for p in map(cmake_path, vals) if p and p != "tests")
    return {n: CMakeTest(tuple(t.get("sources", ())), tuple(t.get("includes", ())),
                         t.get("widgets", False) or any("Widgets" in a for a in t.get("libs", ())),
                         tuple(t.get("libs", ())))
            for n, t in found.items()}


CMAKE_TESTS = parse_cmake_tests()


def discover_tests() -> list[str]:
    """Tests CMake builds that have a tests/<name>.cpp."""
    return sorted(n for n in CMAKE_TESTS if n not in NOT_IN_SLN
                  and os.path.exists(os.path.join(TESTS_DIR, n + ".cpp")))


def merged_extras(name: str) -> TestExtras:
    """What CMake gives the test plus its TEST_EXTRAS entry. As in emule_add_test(), GUI and
    daemon sources are not compiled into the test: it links emulegui.lib / emuledaemon.lib."""
    cm = CMAKE_TESTS.get(name, CMakeTest())
    own = TEST_EXTRAS.get(name, NO_EXTRAS)
    gui = any(s.startswith("src/gui/") for s in cm.sources)
    daemon = any(s.startswith("src/daemon/") for s in cm.sources)
    ed3k = daemon or "eMule::Ed3k" in cm.libs   # emuledaemon links emuleed3k and emulebt

    if ed3k:
        base = replace(ED3K_EXTRAS, folder=ED3K_EXTRAS.folder if "eMule::Ed3k" in cm.libs else None)
    elif "eMule::Bt" in cm.libs:
        base = TestExtras(includes=BT_INCLUDES, libs=BT_LIBS, deps=(EMULEBT_GUID,))
    elif {"eMule::Usenet", "emule_par2"} & set(cm.libs):
        base = TestExtras(defines=PAR2_DEFINES)
    else:
        base = NO_EXTRAS
    folder = own.folder or base.folder or ("BitTorrent" if "eMule::Bt" in cm.libs else None)

    # the template already has tests and these
    default = {"src/core", "src/ipc", "src/usenet", "src/indexer"}
    return TestExtras(
        includes=tuple(dict.fromkeys(i for i in (*cm.includes, *base.includes) if i not in default)),
        defines=own.defines + base.defines,
        libs=("emulegui.lib;" if gui else "") + ("emuledaemon.lib;" if daemon else "") + base.libs,
        sources=tuple(s for s in dict.fromkeys(cm.sources) if not s.startswith(("src/gui/", "src/daemon/"))),
        widgets=gui or cm.widgets,
        deps=(*((EMULEGUI_GUID,) if gui else ()), *((EMULEDAEMON_GUID,) if daemon else ()),
              *base.deps, *own.deps),
        folder=folder)


def existing_guid(name: str) -> str | None:
    """The GUID a project already has: its vcxproj, else its .sln entry."""
    path = os.path.join(VS_DIR, f"{name}.vcxproj")
    if os.path.exists(path):
        with open(path, encoding="utf-8-sig", errors="replace") as f:
            m = re.search(r"<ProjectGuid>(\{[0-9A-Fa-f-]+\})</ProjectGuid>", f.read())
            if m:
                return m.group(1).upper()
    if os.path.exists(SLN_PATH):
        with open(SLN_PATH, encoding="utf-8-sig", errors="replace") as f:
            m = re.search(r'^Project\("[^"]+"\) = "' + re.escape(name) + r'", "[^"]+", "(\{[^}]+\})"',
                          f.read(), re.M)
            if m:
                return m.group(1).upper()
    return None


def project_guid(name: str) -> str:
    return existing_guid(name) or make_guid(name)


def vs_path(repo_rel: str) -> str:
    """Repo-relative path as seen from tests/vs."""
    return "..\\..\\" + repo_rel.replace("/", "\\")


def moc_headers(sources: tuple[str, ...]) -> list[str]:
    """Headers next to the extra sources that declare Q_OBJECT."""
    headers = []
    for src in sources:
        header = os.path.splitext(src)[0] + ".h"
        path = os.path.join(PROJECT_ROOT, header)
        if os.path.exists(path):
            with open(path, encoding="utf-8", errors="replace") as f:
                if "Q_OBJECT" in f.read():
                    headers.append(header)
    return headers


def sources_xml(extras: TestExtras) -> str:
    """Extra ClCompile and QtRcc items, then QtMoc items in their own ItemGroup."""
    cpps = tuple(s for s in extras.sources if not s.endswith(".qrc"))
    xml = "".join(f'\n    <ClCompile Include="{vs_path(s)}" />' for s in cpps)
    xml += "".join(f'\n    <QtRcc Include="{vs_path(s)}" />' for s in extras.sources if s.endswith(".qrc"))
    headers = moc_headers(cpps)
    if headers:
        xml += "\n  </ItemGroup>\n  <ItemGroup>"
        for h in headers:
            xml += (f'\n    <QtMoc Include="{vs_path(h)}">'
                    "\n      <QtMocFileName>moc_%(Filename).cpp</QtMocFileName>"
                    "\n    </QtMoc>")
    return xml


def moc_defines(name: str, defines: str) -> str:
    """-D switches for moc, which sees no compiler defines: it must find the slots under #ifdef."""
    with open(os.path.join(TESTS_DIR, name + ".cpp"), encoding="utf-8", errors="replace") as f:
        used = set(re.findall(r"EMULE_HAVE_\w+", f.read()))
    # defined through $(EmuleXxxDefines): empty when the module is off
    macros = {"EMULE_HAVE_BITTORRENT": "$(EmuleBtMoc)", "EMULE_HAVE_ED3K": "$(EmuleEd3kMoc)",
              "EMULE_HAVE_HOSTER_JD": "$(EmuleHosterJdMoc)", "EMULE_HAVE_QUIC_NATT": "-DEMULE_HAVE_QUIC_NATT=1"}
    if "EMULE_HAVE_PAR2" in defines:
        macros["EMULE_HAVE_PAR2"] = "-DEMULE_HAVE_PAR2=1"
    return "".join(f" {flag}" for macro, flag in macros.items() if macro in used)


def generate_vcxproj(name: str) -> str:
    extras = merged_extras(name)
    return VCXPROJ_TEMPLATE.format(
        name=name,
        guid=project_guid(name),
        includes="".join(vs_path(i) + ";" for i in extras.includes),
        defines=extras.defines,
        moc_defines=moc_defines(name, extras.defines),
        libs=extras.libs,
        bigobj=" /bigobj" if name in BIGOBJ_TESTS else "",
        qt_modules=DEFAULT_QT_MODULES + (";widgets" if extras.widgets else ""),
        sources=sources_xml(extras),
    ).rstrip("\r\n")


def test_deps(name: str) -> list[str]:
    extras = merged_extras(name)
    return [EMULECORE_GUID, EMULEIPC_GUID, EMULEINDEXER_GUID, EMULEUSENET_GUID, *extras.deps]


def folder_guid(folder: str) -> str:
    return make_guid(f"folder-{folder}")


def test_parent(name: str) -> str:
    """Solution folder a test sits in: Tests, or a sub-folder of it."""
    folder = merged_extras(name).folder
    return folder_guid(folder) if folder else TESTS_FOLDER_GUID


def sub_folders(test_names: list[str]) -> list[str]:
    return sorted({f for t in test_names if (f := merged_extras(t).folder)})


def project_lines(name: str, rel_path: str, guid: str, deps: list[str],
                  type_guid: str = VS_CPP_PROJECT_TYPE) -> list[str]:
    lines = [f'Project("{type_guid}") = "{name}", "{rel_path}", "{guid}"']
    if deps:
        lines.append("\tProjectSection(ProjectDependencies) = postProject")
        lines += [f"\t\t{d} = {d}" for d in deps]
        lines.append("\tEndProjectSection")
    lines.append("EndProject")
    return lines


def config_lines(guid: str) -> list[str]:
    return [f"\t\t{guid}.{cfg}|x64.{kind} = {cfg}|x64"
            for cfg in ("Debug", "Release") for kind in ("ActiveCfg", "Build.0")]


def prune_sln(sln: str, keep: set[str]) -> tuple[str, list[str]]:
    """Drop test projects (..\\tests\\vs\\*.vcxproj) not in @p keep, with their config and
    nesting lines. Everything else stays."""
    lines = sln.split("\n")
    gone: dict[str, str] = {}
    for line in lines:
        m = re.match(r'Project\("[^"]+"\) = "([^"]+)", "\.\.\\tests\\vs\\[^"]+", "(\{[^}]+\})"', line)
        if m and m.group(1) not in keep:
            gone[m.group(2).upper()] = m.group(1)
    if not gone:
        return sln, []
    out, skip = [], False
    for line in lines:
        if line.startswith("Project("):
            skip = any(line.rstrip().upper().endswith(f'"{g}"') for g in gone)
        if skip:
            if line.strip() == "EndProject":
                skip = False
            continue
        if any(line.strip().upper().startswith(g) for g in gone):
            continue   # config and nesting lines start with the GUID
        out.append(line)
    return "\n".join(out), sorted(gone.values())


def patch_sln(sln: str, test_names: list[str]) -> str:
    """Add the given tests (and their sub-folders) to an existing .sln, leaving everything
    else as is. Entries already present are kept."""
    lines = sln.split("\n")

    def present(guid: str, name: str | None = None) -> bool:
        return any(line.startswith("Project(") and (line.rstrip().upper().endswith(f'"{guid}"')
                   or (name and f'= "{name}", ' in line)) for line in lines)

    def update_deps(name: str, guid: str) -> None:
        start = next(i for i, line in enumerate(lines) if line.startswith("Project(")
                     and (line.rstrip().upper().endswith(f'"{guid}"') or f'= "{name}", ' in line))
        end = next(i for i in range(start, len(lines)) if lines[i].strip() == "EndProject")
        block = project_lines(name, "", guid, test_deps(name))[1:-1]
        have = {line.strip() for line in lines[start + 1:end]}
        if have != {line.strip() for line in block}:
            lines[start + 1:end] = block

    new_projects, new_configs, new_nested = [], [], []
    for folder in sub_folders(test_names):
        guid = folder_guid(folder)
        if not present(guid):
            new_projects += project_lines(folder, folder, guid, [], VS_FOLDER_TYPE)
            new_nested.append(f"\t\t{guid} = {TESTS_FOLDER_GUID}")
    for tname in test_names:
        guid = project_guid(tname)
        if present(guid, tname):
            update_deps(tname, guid)
            continue
        new_projects += project_lines(tname, f"..\\tests\\vs\\{tname}.vcxproj", guid,
                                      test_deps(tname))
        new_configs += config_lines(guid)
        new_nested.append(f"\t\t{guid} = {test_parent(tname)}")

    def insert_before_end_of(section: str, new: list[str]) -> None:
        start = next(i for i, line in enumerate(lines) if section in line)
        end = next(i for i in range(start, len(lines)) if "EndGlobalSection" in lines[i])
        lines[end:end] = new

    if new_projects:
        glob_idx = next(i for i, line in enumerate(lines) if line.rstrip() == "Global")
        lines[glob_idx:glob_idx] = new_projects
        insert_before_end_of("GlobalSection(ProjectConfigurationPlatforms)", new_configs)
        insert_before_end_of("GlobalSection(NestedProjects)", new_nested)
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--only", nargs="+", metavar="TEST",
                        help="just these tests; the .sln only gains them")
    parser.add_argument("--check", action="store_true",
                        help="list what would change, write nothing; exit 1 on drift")
    args = parser.parse_args()

    all_tests = discover_tests()
    test_names = all_tests
    if args.only:
        unknown = sorted(set(args.only) - set(all_tests))
        if unknown:
            parser.error(f"not an emule_add_test() in tests/CMakeLists.txt: {', '.join(unknown)}")
        test_names = sorted(args.only)
    print(f"{len(test_names)} tests from tests/CMakeLists.txt")

    changed = []
    for name in test_names:
        path = os.path.join(VS_DIR, f"{name}.vcxproj")
        content = generate_vcxproj(name)
        old = None
        if os.path.exists(path):
            with open(path, encoding="utf-8-sig", newline="") as f:
                old = f.read().replace("\r\n", "\n").rstrip("\n")
        if old == content.rstrip("\n"):
            continue
        changed.append(name)
        print(f"  {'new' if old is None else 'changed'}: {name}")
        if not args.check:
            os.makedirs(VS_DIR, exist_ok=True)
            with open(path, "w", encoding="utf-8", newline="\r\n") as f:
                f.write(content)

    # utf-8-sig: keep the BOM VS writes; CRLFs kept as read
    with open(SLN_PATH, encoding="utf-8-sig", newline="") as f:
        sln = f.read()
    crlf = "\r\n" in sln
    new_sln = sln.replace("\r\n", "\n")
    removed = []
    if not args.only:
        new_sln, removed = prune_sln(new_sln, set(all_tests))
    new_sln = patch_sln(new_sln, test_names)
    if crlf:
        new_sln = new_sln.replace("\n", "\r\n")
    for name in removed:
        print(f"  .sln drops: {name}")
    sln_changed = new_sln != sln
    if sln_changed:
        print(f"  .sln changed")
        if not args.check:
            with open(SLN_PATH, "w", encoding="utf-8-sig", newline="") as f:
                f.write(new_sln)

    verb = "would change" if args.check else "written"
    print(f"{len(changed)} vcxproj {verb}; .sln {'changed' if sln_changed else 'unchanged'}")
    if args.check and (changed or sln_changed):
        sys.exit(1)


if __name__ == "__main__":
    main()
