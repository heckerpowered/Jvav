
(()=>{
const box=document.querySelector('.jvav-film')
const zh=document.documentElement.lang.startsWith('zh')
const video=box.querySelector('video')
const toggle=box.querySelector('.jvav-toggle')
const endLinks=box.querySelector('.jvav-outro')
const motion=matchMedia('(prefers-reduced-motion: reduce)')
let wantsPlay=!motion.matches, visible=true
const icons={
 play:'<path d="M6 4L20 12L6 20Z" style="fill:currentColor"/>',
 pause:'<path d="M8 5V19M16 5V19" style="stroke-width:4"/>',
 replay:'<path d="M3.5 10a8.5 8.5 0 1 1 2.1 8M3.5 4v6h6"/>'
}
function update(){
  endLinks.hidden=video.currentTime<Number(endLinks.dataset.start)
}
function state(){
  const key=video.ended?'replay':video.paused?'play':'pause'
  const title=(zh?{play:'播放',pause:'暂停',replay:'重播'}:{play:'Play',pause:'Pause',replay:'Replay'})[key]
  toggle.setAttribute('aria-label',title)
  toggle.dataset.state=key
  toggle.querySelector('svg').innerHTML=icons[key]
}
function reconcile(){
  if(!visible||document.hidden||!wantsPlay)video.pause()
  else video.play().catch(state)
}
function activate(){
  wantsPlay=video.paused||video.ended
  if(video.ended){video.currentTime=0;update()}
  reconcile()
}
for(const event of ['loadedmetadata','timeupdate','seeked'])video.addEventListener(event,update)
for(const event of ['play','playing','pause','ended'])video.addEventListener(event,state)
video.addEventListener('ended',()=>{wantsPlay=false;update()})
toggle.addEventListener('click',activate)
document.addEventListener('visibilitychange',reconcile)
motion.addEventListener('change',()=>{wantsPlay=!motion.matches&&!video.ended;reconcile()})
new IntersectionObserver(entries=>{
  const on=entries[0].intersectionRatio>=.25
  if(visible!==on){visible=on;reconcile()}
},{threshold:[0,.25]}).observe(box.querySelector('.jvav-screen'))
video.muted=true
state()
update()
reconcile()
})()
