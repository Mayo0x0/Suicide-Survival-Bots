import sys
try:
  from ambuild2 import run, util
except:
  sys.stderr.write('AMBuild 2 must be installed.\n')
  sys.stderr.write('Install with: pip install git+https://github.com/alliedmodders/ambuild.git\n')
  sys.exit(1)

def make_objdir_name(p):
    return 'obj-' + util.Platform() + '-' + p.target_arch

parser = run.BuildParser(sourcePath=sys.path[0], api='2.1')
parser.default_arch = 'x86'
parser.default_build_folder = make_objdir_name
parser.options.add_option('--hl2sdk-root', type=str, dest='hl2sdk_root', default=None,
                       help='Root search folder for HL2SDKs (expects hl2sdk-orangebox inside)')
parser.options.add_option('--mms_path', type=str, dest='mms_path', default=None,
                       help='Metamod:Source source tree folder')
parser.options.add_option('--enable-debug', action='store_const', const='1', dest='debug',
                       help='Enable debugging symbols')
parser.options.add_option('--enable-optimize', action='store_const', const='1', dest='opt',
                       help='Enable optimization')
parser.options.add_option('-s', '--sdks', default='ep2', dest='sdks',
                       help='Build against specified SDKs (default: ep2 for Orange Box / SDK 2007)')
parser.options.add_option('--enable-tests', default=False, dest='enable_tests', action='store_true',
                       help='Build tests.')
parser.Configure()
