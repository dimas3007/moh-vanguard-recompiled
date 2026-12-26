"""campaign.py <iso> <memory card folder>: load the second entry of the profile list, then finish all eleven
levels in turn with the script command "endlevel". The card folder (the one that holds slot0) must hold one
new profile without progress; it is copied. Pictures and log go to build/run/camp, about 11 minutes."""
import subprocess,os,shutil,sys
out='build/run/camp'; shutil.rmtree(out,ignore_errors=True); os.makedirs(out)
card=os.path.abspath(out+'/card'); shutil.copytree(sys.argv[2],card)
s=['wait 7000']+['key enter 120','wait 3000']*3+['wait 6000','key down 120','wait 3000','key down 120','wait 700']+['key enter 120','wait 4000']*7
s+=['key enter 120','wait 4000']*4+['wait 15000']
for l in range(11):
    s+=['player','dump %s/L%02d_a.ppm'%(out,l),'endlevel','wait 3500']
    for k in range(11): s+=['dump %s/L%02d_b%02d.ppm'%(out,l,k),'key enter 120','wait 3800']
s+=['wait 5000','dump %s/L99.ppm'%out,'exit']
open(out+'/s.txt','w').write('\n'.join(s)+'\n')
env=dict(os.environ,MOH_WINDOW_BACKGROUND='1',MOH_AUDIO_DEVICE='0',MOH_MEMCARD_DIR=card)
rc=subprocess.run([os.path.abspath('build/moh_vanguard.exe'),'--script',out+'/s.txt','--window',sys.argv[1]],env=env,stdin=subprocess.DEVNULL,stdout=open(out+'/log','w'),stderr=subprocess.STDOUT,timeout=900,creationflags=0x4000).returncode
print('rc',rc)
