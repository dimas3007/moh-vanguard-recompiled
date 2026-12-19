import glob,sys
from PIL import Image
d=sys.argv[1]
fs=sorted(glob.glob(d+'/*.ppm')); ims=[Image.open(f).convert('RGB').resize((320,224)) for f in fs]
cols=4; W=Image.new('RGB',(324*cols,228*((len(ims)+cols-1)//cols)),(255,0,0))
for i,im in enumerate(ims): W.paste(im,((i%cols)*324,(i//cols)*228))
W.save(d+'/grid.png')
