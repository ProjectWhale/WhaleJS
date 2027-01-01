import type { Order } from "./model"

export function subtotal(order: Pick<Order, "price" | "quantity">): number {
    return order.price * order.quantity
}

export const invoice = subtotal({ price: 21, quantity: 2 })
