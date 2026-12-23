# crossyload

I was wondering if Clawd could get the Android Crossy Road app to run natively on 
my Mac. They're both ARM64... how hard can it be?

(also tbh I had forgotten the whole feature apple silicon has where you can 
natively run iOS apps... on second thought... maybe should've just used that)

Turns out I still have zero clue how hard it was but Clawd figured it out and now 
it works, which is really funny. How does it work? That's a great question...

(the following is according to clawd not me:) put your APKs (base + splits, pulled
from a device) in `crossyroad/`, then `tools/install.sh`.

There's a browser version too, see [web/README.md](web/README.md).
