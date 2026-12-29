#!/usr/bin/env python3
"""Writes the solutions and projects for Visual Studio 2022 and 2026 from the CMake files.

  scripts/make_vs_projects.py           writes them
  scripts/make_vs_projects.py --check   only says whether they are up to date
"""
import re
import sys
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SPACE = uuid.UUID("6f1c7d0e-5b1c-4d8e-9d1a-54532d454449")
CPP = "{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}"
FOLDER = "{2150E333-8FDC-42A3-9474-1A3956D46DE8}"


def guid(name):
    return "{" + str(uuid.uuid5(SPACE, name)).upper() + "}"


def sources(folder, target):
    """Files of add_library/add_executable(target ...) in folder/CMakeLists.txt"""
    text = (ROOT / folder / "CMakeLists.txt").read_text(encoding="utf-8")
    body = re.search(r"add_(?:library|executable)\(" + target + r"\s([^)]*)\)", text).group(1)
    return [folder + "/" + f for f in body.split() if re.search(r"\.(cpp|h)$", f)]


PROJECTS = [
    dict(name="TsEditSender", folder="app", type="Application", subsystem="Windows", qt=True, ffmpeg=True, deploy=True, refs=["TsEditSenderUi", "tscore"], icon=False),
    dict(name="TsEditSenderUi", folder="app", type="StaticLibrary", qt=True, ffmpeg=True, refs=[]),
    dict(name="tscore", folder="core", type="StaticLibrary", refs=[]),
    dict(name="tstool", folder="tools", type="Application", subsystem="Console", refs=["tscore"]),
    dict(name="tscore_tests", folder="tests", type="Application", subsystem="Console", refs=["tscore"], group="Tests"),
    dict(name="ui_tests", folder="tests", type="Application", subsystem="Console", qt=True, ffmpeg=True, refs=["TsEditSenderUi", "tscore", "TsEditSender!"], group="Tests"),
]


def project(p):
    files = [f.replace("/", "\\") for f in sources(p["folder"], p["name"])]
    headers = [f for f in files if f.endswith(".h")]
    units = [f for f in files if f.endswith(".cpp")]
    flags = "".join(f"    <{k}>true</{k}>\n" for k, on in (("TseUseQt", p.get("qt")), ("TseUseFFmpeg", p.get("ffmpeg")), ("TseDeployQt", p.get("deploy"))) if on)
    out = ['<?xml version="1.0" encoding="utf-8"?>',
           '<Project DefaultTargets="Build" xmlns="http://schemas.microsoft.com/developer/msbuild/2003">',
           '  <ItemGroup Label="ProjectConfigurations">']
    for c in ("Debug", "Release"):
        out += [f'    <ProjectConfiguration Include="{c}|x64">', f"      <Configuration>{c}</Configuration>", "      <Platform>x64</Platform>", "    </ProjectConfiguration>"]
    out += ["  </ItemGroup>", '  <PropertyGroup Label="Globals">', "    <VCProjectVersion>17.0</VCProjectVersion>", "    <Keyword>Win32Proj</Keyword>",
            f"    <ProjectGuid>{guid(p['name'])}</ProjectGuid>", f"    <RootNamespace>{p['name']}</RootNamespace>",
            "    <WindowsTargetPlatformVersion>10.0</WindowsTargetPlatformVersion>", flags.rstrip("\n") or None, "  </PropertyGroup>",
            '  <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.Default.props" />',
            "  <!-- The toolset of the Visual Studio that opens the project: v143 in 2022, v145 in 2026 -->",
            '  <PropertyGroup Label="Configuration">', f"    <ConfigurationType>{p['type']}</ConfigurationType>",
            "    <PlatformToolset>$(DefaultPlatformToolset)</PlatformToolset>", "    <CharacterSet>Unicode</CharacterSet>",
            "    <UseDebugLibraries Condition=\"'$(Configuration)'=='Debug'\">true</UseDebugLibraries>",
            "    <UseDebugLibraries Condition=\"'$(Configuration)'=='Release'\">false</UseDebugLibraries>", "  </PropertyGroup>",
            '  <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.props" />', '  <ImportGroup Label="PropertySheets">',
            '    <Import Project="$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props" Condition="exists(\'$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props\')" Label="LocalAppDataPlatform" />',
            '    <Import Project="TsEditSender.props" />', "  </ImportGroup>"]
    if p.get("subsystem"):
        out += ["  <ItemDefinitionGroup>", "    <Link>", f"      <SubSystem>{p['subsystem']}</SubSystem>"]
        if p["subsystem"] == "Windows":
            out += ["      <EntryPointSymbol>mainCRTStartup</EntryPointSymbol>"]
        out += ["    </Link>", "  </ItemDefinitionGroup>"]
    for tag, group in (("ClInclude", headers), ("ClCompile", units)):
        if group:
            out += ["  <ItemGroup>"] + [f'    <{tag} Include="..\\{f}" />' for f in group] + ["  </ItemGroup>"]
    if p["refs"]:
        out += ["  <ItemGroup>"]
        for r in p["refs"]:
            name = r.rstrip("!")
            out += [f'    <ProjectReference Include="{name}.vcxproj">', f"      <Project>{guid(name)}</Project>"]
            if r.endswith("!"):  # only has to be built before
                out += ["      <ReferenceOutputAssembly>false</ReferenceOutputAssembly>", "      <LinkLibraryDependencies>false</LinkLibraryDependencies>"]
            out += ["    </ProjectReference>"]
        out += ["  </ItemGroup>"]
    out += ['  <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.targets" />', '  <Import Project="TsEditSender.targets" />', "</Project>", ""]
    return "\n".join(x for x in out if x is not None)


def solution(year):
    version = {"2022": ("17", "17.0.31903.59"), "2026": ("18", "18.0.11205.157")}[year]
    out = ["", "Microsoft Visual Studio Solution File, Format Version 12.00", f"# Visual Studio Version {version[0]}", f"VisualStudioVersion = {version[1]}", "MinimumVisualStudioVersion = 17.0.31903.59"]
    for p in PROJECTS:
        out += [f'Project("{CPP}") = "{p["name"]}", "vs\\{p["name"]}.vcxproj", "{guid(p["name"])}"', "EndProject"]
    out += [f'Project("{FOLDER}") = "Tests", "Tests", "{guid("folder Tests")}"', "EndProject",
            f'Project("{FOLDER}") = "Settings", "Settings", "{guid("folder Settings")}"', "\tProjectSection(SolutionItems) = preProject",
            "\t\tREADME.md = README.md", "\t\tvs\\TsEditSender.props = vs\\TsEditSender.props", "\t\tvs\\TsEditSender.targets = vs\\TsEditSender.targets", "\tEndProjectSection", "EndProject",
            "Global", "\tGlobalSection(SolutionConfigurationPlatforms) = preSolution", "\t\tDebug|x64 = Debug|x64", "\t\tRelease|x64 = Release|x64", "\tEndGlobalSection",
            "\tGlobalSection(ProjectConfigurationPlatforms) = postSolution"]
    for p in PROJECTS:
        for c in ("Debug|x64", "Release|x64"):
            out += [f"\t\t{guid(p['name'])}.{c}.ActiveCfg = {c}", f"\t\t{guid(p['name'])}.{c}.Build.0 = {c}"]
    out += ["\tEndGlobalSection", "\tGlobalSection(NestedProjects) = preSolution"]
    out += [f"\t\t{guid(p['name'])} = {guid('folder Tests')}" for p in PROJECTS if p.get("group")]
    out += ["\tEndGlobalSection", "\tGlobalSection(SolutionProperties) = preSolution", "\t\tHideSolutionNode = FALSE", "\tEndGlobalSection", "EndGlobal", ""]
    return "\n".join(out)


def main():
    files = {ROOT / "vs" / (p["name"] + ".vcxproj"): project(p) for p in PROJECTS}
    files.update({ROOT / f"TsEditSender_vs{y}.sln": solution(y) for y in ("2022", "2026")})
    old = [str(f.relative_to(ROOT)) for f, text in files.items() if not f.exists() or f.read_text(encoding="utf-8-sig") != text]
    if "--check" in sys.argv:
        print("Not up to date, run scripts/make_vs_projects.py: " + ", ".join(old) if old else "Up to date")
        return 1 if old else 0
    for f, text in files.items():
        f.write_text(text, encoding="utf-8-sig", newline="\r\n")
    print("Written: " + (", ".join(old) or "nothing new"))
    return 0


sys.exit(main())
