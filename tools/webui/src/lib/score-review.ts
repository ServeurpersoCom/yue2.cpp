// Non-blocking so cancellation, progress and the server's timeout still work.
const open = new Map<string, HTMLDialogElement>();
export function dismissScoreReview(id: string) { open.get(id)?.remove(); open.delete(id); }
export function showScoreReview(id: string, seq: number, reason: string) {
 const existing=open.get(id); if(existing?.dataset.seq===String(seq)) return;
 dismissScoreReview(id);
 const dialog=document.createElement('dialog'); dialog.dataset.seq=String(seq); open.set(id,dialog);
 dialog.setAttribute('aria-label','Review vocal score'); dialog.style.cssText='max-width:32rem;padding:1.5rem;border-radius:1rem';
 const budget=reason.startsWith('Audio budget:');
 const h=document.createElement('h3'); h.textContent=budget?'Length exceeds available audio budget':'Vocal score needs review'; dialog.setAttribute('aria-label',h.textContent);
 const p=document.createElement('p'); p.textContent=`${reason}. Audio has not been rendered. Choose within five minutes or this job cancels.`;
 dialog.append(h,p); dialog.oncancel=e=>e.preventDefault();
 for(const [action,label] of [['replan','Replan with new seed'],['render','Render anyway'],['cancel','Cancel job']]){
  if(budget && action==='replan') continue;
  const b=document.createElement('button'); b.textContent=budget && action==='render'?'Render shorter take':label; b.type='button'; b.style.margin='.3rem';
  b.onclick=async()=>{ const buttons=dialog.querySelectorAll('button'); buttons.forEach(x=>x.disabled=true);
   try {const q=action==='cancel'?'cancel=1':`review=${action}&review_id=${seq}`;
    const res=await fetch(`job?id=${encodeURIComponent(id)}&${q}`,{method:'POST'}); if(!res.ok && res.status!==409) throw Error(String(res.status)); dismissScoreReview(id);
   }catch{p.textContent='Could not send the decision. Check the connection and try again.';buttons.forEach(x=>x.disabled=false);} };
  dialog.append(b);
 }
 document.body.append(dialog);dialog.showModal();
}
