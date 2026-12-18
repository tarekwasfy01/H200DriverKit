#!/usr/bin/env python3
"""Generate the checked-in Xcode project without external dependencies."""
from pathlib import Path
import hashlib
import json
import plistlib

root = Path(__file__).resolve().parents[1]
objects = {}
def ident(key):
    return hashlib.sha256(key.encode()).hexdigest()[:24].upper()
def obj(key, isa, **fields):
    i = ident(key)
    objects[i] = dict(isa=isa, **fields)
    return i
def ref(key):
    return ident(key)
def file(key, path, kind, tree='<group>'):
    return obj(key, 'PBXFileReference', lastKnownFileType=kind, path=path, sourceTree=tree)
def buildfile(key, f, **kw):
    return obj(key, 'PBXBuildFile', fileRef=f, **kw)
def phase(key, isa, files, **kw):
    return obj(key, isa, buildActionMask=2147483647, files=files, runOnlyForDeploymentPostprocessing=0, **kw)
def group(key, children, **kw):
    return obj(key, 'PBXGroup', children=children, sourceTree='<group>', **kw)
def configs(key, settings):
    ids=[]
    for name in ['Debug','Release']:
        ids.append(obj(key+name, 'XCBuildConfiguration', buildSettings=settings.copy(), name=name))
    return obj(key+'list','XCConfigurationList',buildConfigurations=ids,
               defaultConfigurationIsVisible=0,defaultConfigurationName='Debug')
def dep(key, target):
    proxy=obj(key+'proxy','PBXContainerItemProxy',containerPortal=ref('project'),
              proxyType=1,remoteGlobalIDString=ref(target),remoteInfo=target)
    return obj(key,'PBXTargetDependency',target=ref(target),targetProxy=proxy)
def product(key, path, kind):
    return obj(key,'PBXFileReference',explicitFileType=kind,includeInIndex=0,path=path,sourceTree='BUILT_PRODUCTS_DIR')

driver_iig=file('iig','driverkit/H200Driver/H200Driver.iig','sourcecode.iig')
core_cpp=file('corecpp','driverkit/H200Driver/DriverKitCoreCompile.cpp','sourcecode.cpp.cpp')
driver_cpp=file('cpp','driverkit/H200Driver/H200Driver.cpp','sourcecode.cpp.cpp')
host_swift=file('swift','driverkit/Host/main.swift','sourcecode.swift')
host_icon=file('hosticon','driverkit/Host/Assets/H200Host.icns','image.icns')
dext=product('dext','com.tarekwasfy.h200.driver.dext','wrapper.driver-extension')
app=product('app','H200Host.app','wrapper.application')
dsrc=phase('dsrc','PBXSourcesBuildPhase',[buildfile('biig',driver_iig),buildfile('bcpp',driver_cpp),buildfile('bcore',core_cpp)])
hsrc=phase('hsrc','PBXSourcesBuildPhase',[buildfile('bswift',host_swift)])
dlink=phase('dlink','PBXFrameworksBuildPhase',[])
hlink=phase('hlink','PBXFrameworksBuildPhase',[])
dres=phase('dres','PBXResourcesBuildPhase',[buildfile('bdicon',host_icon)])
hres=phase('hres','PBXResourcesBuildPhase',[buildfile('bicon',host_icon)])
embed=phase('embed','PBXCopyFilesBuildPhase',[buildfile('bdext',dext,settings={'ATTRIBUTES':['CodeSignOnCopy','RemoveHeadersOnCopy']})],
            dstPath='$(SYSTEM_EXTENSIONS_FOLDER_PATH)',dstSubfolderSpec=1,name='Embed System Extensions')
common={'CLANG_CXX_LANGUAGE_STANDARD':'c++17','CLANG_ENABLE_MODULES':'YES',
        'CODE_SIGN_STYLE':'Manual','DEVELOPMENT_TEAM':'9NND3237CS',
        'CURRENT_PROJECT_VERSION':'28','MARKETING_VERSION':'0.4.24',
        'GENERATE_INFOPLIST_FILE':'YES','SWIFT_VERSION':'5.0'}
projectcfg=configs('projectcfg',common)
ds=dict(common,SDKROOT='driverkit',SUPPORTED_PLATFORMS='driverkit',DRIVERKIT_DEPLOYMENT_TARGET='24.0',
        PRODUCT_BUNDLE_IDENTIFIER='com.tarekwasfy.h200.driver',PRODUCT_NAME='com.tarekwasfy.h200.driver',
        INFOPLIST_FILE='driverkit/H200Driver/Info.plist',CODE_SIGN_ENTITLEMENTS='driverkit/H200Driver.Development.entitlements',
        SKIP_INSTALL='YES',GCC_PREPROCESSOR_DEFINITIONS='$(inherited) unix=1',
        HEADER_SEARCH_PATHS='$(inherited) $(SRCROOT)/driverkit/compat $(SRCROOT)/src $(SRCROOT)',OTHER_LDFLAGS='$(inherited) -framework SCSIControllerDriverKit -framework PCIDriverKit',
        FRAMEWORK_SEARCH_PATHS='$(inherited) $(SDKROOT)/System/DriverKit/System/Library/Frameworks')
hs=dict(common,SDKROOT='macosx',SUPPORTED_PLATFORMS='macosx',MACOSX_DEPLOYMENT_TARGET='15.0',
        PRODUCT_BUNDLE_IDENTIFIER='com.tarekwasfy.h200',PRODUCT_NAME='H200Host',
        CODE_SIGN_ENTITLEMENTS='driverkit/Host.entitlements',INFOPLIST_KEY_LSApplicationCategoryType='public.app-category.utilities',
        INFOPLIST_KEY_CFBundleDisplayName='H200Host',INFOPLIST_KEY_CFBundleIconFile='H200Host.icns')
dt=obj('driver','PBXNativeTarget',buildConfigurationList=configs('dcfg',ds),
       buildPhases=[dsrc,dlink,dres],buildRules=[],dependencies=[],name='H200Driver',
       productName='com.tarekwasfy.h200.driver',productReference=dext,productType='com.apple.product-type.driver-extension')
ht=obj('host','PBXNativeTarget',buildConfigurationList=configs('hcfg',hs),
       buildPhases=[hsrc,hlink,hres,embed],buildRules=[],dependencies=[dep('hostdep','driver')],
       name='H200Host',productName='H200Host',productReference=app,productType='com.apple.product-type.application')
products=group('products',[dext,app],name='Products')
main=group('main',[driver_iig,driver_cpp,core_cpp,host_swift,host_icon,products])
project=obj('project','PBXProject',attributes={'LastUpgradeCheck':'2650'},
            buildConfigurationList=projectcfg,compatibilityVersion='Xcode 14.0',
            developmentRegion='en',hasScannedForEncodings=0,knownRegions=['en','Base'],
            mainGroup=main,productRefGroup=products,projectDirPath='',projectRoot='',targets=[dt,ht])
def serialize(v, indent=0):
    pad='\t'*indent
    if isinstance(v,dict):
        return '{\n'+''.join('\t'*(indent+1)+json.dumps(str(k))+' = '+serialize(x,indent+1)+';\n' for k,x in v.items())+pad+'}'
    if isinstance(v,list):
        return '(\n'+''.join('\t'*(indent+1)+serialize(x,indent+1)+',\n' for x in v)+pad+')'
    if isinstance(v,int): return str(v)
    return json.dumps(v)
out=root/'H200DriverKit.xcodeproj'
out.mkdir(exist_ok=True)
(out/'project.pbxproj').write_text('// !$*UTF8*$!\n'+serialize(dict(archiveVersion=1,classes={},objectVersion=56,
    objects=objects,rootObject=project))+'\n')
scheme=out/'xcshareddata/xcschemes'
scheme.mkdir(parents=True,exist_ok=True)
(scheme/'H200Host.xcscheme').write_text(f'''<?xml version="1.0" encoding="UTF-8"?>
<Scheme LastUpgradeVersion="2650" version="1.7">
  <BuildAction parallelizeBuildables="YES" buildImplicitDependencies="YES">
    <BuildActionEntries><BuildActionEntry buildForTesting="YES" buildForRunning="YES" buildForProfiling="YES" buildForArchiving="YES" buildForAnalyzing="YES">
      <BuildableReference BuildableIdentifier="primary" BlueprintIdentifier="{ref('host')}" BuildableName="H200Host.app" BlueprintName="H200Host" ReferencedContainer="container:H200DriverKit.xcodeproj"/>
    </BuildActionEntry></BuildActionEntries>
  </BuildAction>
  <LaunchAction buildConfiguration="Debug" selectedDebuggerIdentifier="Xcode.DebuggerFoundation.Debugger.LLDB" selectedLauncherIdentifier="Xcode.DebuggerFoundation.Launcher.LLDB" launchStyle="0">
    <BuildableProductRunnable runnableDebuggingMode="0"><BuildableReference BuildableIdentifier="primary" BlueprintIdentifier="{ref('host')}" BuildableName="H200Host.app" BlueprintName="H200Host" ReferencedContainer="container:H200DriverKit.xcodeproj"/></BuildableProductRunnable>
  </LaunchAction>
  <AnalyzeAction buildConfiguration="Debug"/>
  <ArchiveAction buildConfiguration="Release" revealArchiveInOrganizer="YES"/>
</Scheme>
''')
template=plistlib.loads((root/'driverkit/Personality.template.plist').read_bytes())
template.update(CFBundleIdentifier='$(PRODUCT_BUNDLE_IDENTIFIER)',CFBundleExecutable='$(EXECUTABLE_NAME)',
                CFBundleName='$(PRODUCT_NAME)',CFBundlePackageType='DEXT',
                CFBundleVersion='$(CURRENT_PROJECT_VERSION)',CFBundleShortVersionString='$(MARKETING_VERSION)')
(root/'driverkit/H200Driver/Info.plist').write_bytes(plistlib.dumps(template,sort_keys=False))
