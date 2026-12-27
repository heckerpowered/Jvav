// Keep the banner in the page's drawing surface when an embedded browser
// loses its video layer. The video still owns decoding, timing and playback.
(() => {
  const video = document.querySelector('.jvav-screen video')
  const links = document.querySelector('.jvav-outro')
  const outroStart = Number(links.dataset.start)
  function updateLinks() {
    links.hidden = video.seeking || video.currentTime < outroStart
  }
  for (const event of ['timeupdate', 'seeking', 'seeked', 'playing']) video.addEventListener(event, updateLinks)
  updateLinks()

  const frame = document.createElement('canvas')
  const context = frame.getContext('2d', { alpha: false })
  if (!context) return

  frame.setAttribute('aria-hidden', 'true')
  frame.className = 'spring-frame'
  let request = 0
  let paintedTime = -1

  function paint() {
    if (video.readyState < 2 || video.seeking || !video.videoWidth) return
    if (paintedTime === video.currentTime && frame.isConnected) return
    if (frame.width !== video.videoWidth || frame.height !== video.videoHeight) {
      frame.width = video.videoWidth
      frame.height = video.videoHeight
    }
    context.drawImage(video, 0, 0, frame.width, frame.height)
    if (!frame.isConnected) video.after(frame)
    paintedTime = video.currentTime
  }

  function tick() {
    request = 0
    paint()
    if (!document.hidden && !video.paused && !video.ended) request = requestAnimationFrame(tick)
  }

  function refresh() {
    if (request) cancelAnimationFrame(request)
    paintedTime = -1
    tick()
  }

  for (const event of ['loadeddata', 'playing', 'seeked', 'pause', 'ended']) video.addEventListener(event, refresh)
  document.addEventListener('visibilitychange', refresh)
  frame.addEventListener('contextrestored', refresh)
  window.addEventListener('pageshow', refresh)
  refresh()
})()

