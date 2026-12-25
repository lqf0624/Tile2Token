'use strict'
const buttons = document.querySelectorAll('.buttons button')
const rows = document.querySelectorAll('tbody tr')
const output = document.querySelectorAll('.readouts strong')
const rail = document.querySelector('.rail')
function select(i) {
  const row = rows[i]
  buttons.forEach((button,j) => button.setAttribute('aria-pressed',String(i === j)))
  rows.forEach((r,j) => r.classList.toggle('active',i === j))
  output.forEach((node,j) => node.textContent = row.cells[j + 1].textContent)
  const times = JSON.parse(row.dataset.times)
  rail.querySelectorAll('i,span').forEach((node,j) => {
    const t = times[Math.floor(j/2)]
    node.style.left = (t / 3) + '%'
    if (node.tagName === 'SPAN') node.textContent = t.toFixed(2)
  })
}
buttons.forEach((button,i) => button.addEventListener('click', () => select(i)))
const copy = document.querySelector('.copy')
copy.addEventListener('click', async () => {
  const cmd = document.querySelector('pre code')
  try {
    await navigator.clipboard.writeText(cmd.textContent)
    copy.textContent = copy.dataset.done
  } catch {
    const sel = getSelection()
    sel.selectAllChildren(cmd)
    copy.textContent = copy.dataset.manual
  }
  setTimeout(() => copy.textContent = copy.dataset.original,2200)
})
